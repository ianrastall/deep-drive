// Compiled as C++23 with exceptions, unlike the rest of the window. None leaves this file.
#include "duplicates.h"
#include "paths.h"
#include "text.h"

#include "dupes/recycle_session.hpp"
#include "dupes/results.hpp"
#include "dupes/scan_session.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <system_error>
#include <unordered_set>

using dupes::FileNote;
using dupes::RecycleStatus;

struct RecycleWork { std::vector<dupes::RecycleJob> jobs; };
struct RecycleOutcome::Reports {
    std::vector<dupes::RecycleReport> list;
    size_t asked = 0;
    bool   out_of_memory = false, not_started = false;
};
struct DupeCheck {
    struct File {
        size_t        group, file;
        std::wstring  path;
        uint64_t      size;
        int64_t       mtime;
        RecycleStatus now = RecycleStatus::failed;         // recycled = gone, changed, or failed = as it was
    };
    std::vector<File> files;
};

struct Duplicates::Impl {
    dupes::Results results;
    dupe_summary   sum{};
    bool           stopped = false, busy = false;
    uint64_t       revision = 1;               // rows of older listings mean nothing here
    uint64_t       min_size = 1;
    bool           any = false;                // were found, though they may be gone by now
};

static std::wstring files_text(uint64_t n) { return with_commas(n) + (n == 1 ? L" file" : L" files"); }

// ---- Showing them ----------------------------------------------------------

namespace {
struct Row {
    std::wstring path;
    uint64_t     size = 0, modified = 0;
    uint32_t     group = 0, file = 0;
    uint32_t     name_at = 0;
    const wchar_t *type = nullptr;
    bool         dim = false;
    std::wstring_view name() const { return std::wstring_view(path).substr(name_at); }
};

class DupeListing final : public Listing {
public:
    using Rows = std::shared_ptr<const std::vector<Row>>;      // group by group
    DupeListing(Rows all, std::wstring summary, uint64_t revision, Order o)
        : Listing(DUPLICATES), revision(revision), all_(std::move(all)), summary_(std::move(summary)) {
        order = o;
        arrange();
    }
    uint32_t count() const override { return static_cast<uint32_t>(shown_.size()); }
    const Row &at(uint32_t i) const { return (*all_)[shown_[i]]; }
    RowView row(uint32_t i, std::wstring &) const override {
        const Row &r = at(i);
        RowView v;
        v.name = r.name();
        v.size = r.size;
        v.modified = r.modified;
        v.type_text = r.type;
        return v;
    }
    std::wstring path(uint32_t i) const override { return at(i).path; }
    RowKey key(uint32_t i) const override { return {at(i).path, FDB_NO_PARENT, nullptr}; }
    int64_t find(const RowKey &k) const override {
        for (uint32_t i = 0; i < count(); ++i) if (at(i).path == k.name) return i;
        return -1;
    }
    std::vector<uint32_t> find_all(const std::vector<RowKey> &keys) const override {
        std::unordered_set<std::wstring_view> want;
        for (const RowKey &k : keys) want.insert(k.name);
        std::vector<uint32_t> out;
        for (uint32_t i = 0; !want.empty() && i < count(); ++i) if (want.count(at(i).path)) out.push_back(i);
        return out;
    }
    std::wstring summary() const override { return summary_; }
    Look look(uint32_t i) const override { return {shaded_[i] != 0, at(i).dim}; }
    ListingPtr sorted(Order o, const Cancel &cancel) const override {
        if (cancelled(cancel)) return nullptr;
        return std::make_shared<DupeListing>(all_, summary_, revision, o);
    }
    const uint64_t revision;
private:
    static int text(std::wstring_view a, std::wstring_view b) {
        return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) - CSTR_EQUAL;
    }
    static std::wstring_view extension(const Row &r) {
        const size_t dot = r.name().rfind(L'.');
        return dot == std::wstring_view::npos || dot == 0 ? std::wstring_view() : r.name().substr(dot);
    }
    static std::wstring_view folder(const Row &r) { return std::wstring_view(r.path).substr(0, r.name_at); }
    int compare(const Row &a, const Row &b) const {
        auto number = [](uint64_t x, uint64_t y) { return x < y ? -1 : x > y; };
        int c = 0;
        switch (order.column) {
            case COL_SIZE:     c = number(a.size, b.size); break;
            case COL_MODIFIED: c = number(a.modified, b.modified); break;
            case COL_TYPE:
            case COL_EXTENSION: c = text(extension(a), extension(b)); break;
            case COL_FOLDER:   c = text(folder(a), folder(b)); break;
            case COL_PATH:     c = text(a.path, b.path); break;
            case COL_NAME:     c = text(a.name(), b.name()); break;
            default: break;
        }
        return order.descending ? -c : c;
    }
    // Sorts the files of each group, and the groups by their first file.
    void arrange() {
        const std::vector<Row> &all = *all_;
        auto before = [&](uint32_t a, uint32_t b) { return compare(all[a], all[b]) < 0; };
        shown_.resize(all.size());
        for (uint32_t i = 0; i < shown_.size(); ++i) shown_[i] = i;
        struct Span { uint32_t from, to; };
        std::vector<Span> groups;
        for (uint32_t i = 0, end; i < all.size(); i = end) {
            for (end = i + 1; end < all.size() && all[end].group == all[i].group;) ++end;
            std::stable_sort(shown_.begin() + i, shown_.begin() + end, before);
            groups.push_back({i, end});
        }
        std::stable_sort(groups.begin(), groups.end(), [&](const Span &a, const Span &b) { return before(shown_[a.from], shown_[b.from]); });
        std::vector<uint32_t> out;
        out.reserve(shown_.size());
        shaded_.reserve(shown_.size());
        for (size_t g = 0; g < groups.size(); ++g) {
            out.insert(out.end(), shown_.begin() + groups[g].from, shown_.begin() + groups[g].to);
            shaded_.insert(shaded_.end(), groups[g].to - groups[g].from, g % 2 == 1);
        }
        shown_ = std::move(out);
    }
    Rows                  all_;
    std::wstring          summary_;
    std::vector<uint32_t> shown_;
    std::vector<uint8_t>  shaded_;             // every other group
};
}

Duplicates::Duplicates(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Duplicates::~Duplicates() = default;
size_t Duplicates::groups() const { return impl_->results.groups().size(); }

ListingPtr Duplicates::listing(Order order) const {
    auto rows = std::make_shared<std::vector<Row>>();
    const std::vector<dupes::Group> &groups = impl_->results.groups();
    for (size_t g = 0; g < groups.size(); ++g) {
        const std::vector<dupes::File> &files = groups[g].files;
        for (size_t f = 0; f < files.size(); ++f) {
            Row r;
            r.path = to_wide(files[f].path);
            r.name_at = static_cast<uint32_t>(r.path.rfind(L'\\') + 1);
            r.size = groups[g].size;
            r.modified = static_cast<uint64_t>(files[f].mtime);
            r.group = static_cast<uint32_t>(g);
            r.file = static_cast<uint32_t>(f);
            const FileNote note = impl_->results.note(g, f);
            const bool linked = (f > 0 && files[f - 1].physical == files[f].physical) ||
                                (f + 1 < files.size() && files[f + 1].physical == files[f].physical);
            r.dim = note != FileNote::none;
            r.type = note == FileNote::protected_file ? L"Part of Windows or a program"
                   : note == FileNote::changed        ? L"Changed since the scan"
                   : note == FileNote::not_recyclable ? L"Could not be recycled"
                   : linked                           ? L"Hard link" : nullptr;
            rows->push_back(std::move(r));
        }
    }
    return std::make_shared<DupeListing>(std::move(rows), summary(), impl_->revision, order);
}

std::wstring Duplicates::summary() const {
    uint64_t files = 0, bytes = 0;
    for (const dupes::Group &g : impl_->results.groups()) {
        files += g.files.size();
        bytes += g.reclaimable;
    }
    const size_t n = groups();
    std::wstring s = n == 0 ? std::wstring(impl_->any ? L"No duplicates left" : L"No duplicates found") : with_commas(n) + (n == 1 ? L" group of identical files, " : L" groups of identical files, ") +
        files_text(files) + L". Keeping one of each frees " + size_text(bytes);
    if (impl_->min_size > 1) s += L". Files under " + size_text(impl_->min_size) + L" were left out";
    if (impl_->stopped) s += L". Stopped early, so there may be more";
    if (impl_->sum.issues) s += L". Not compared, because unreadable or just changed: " + with_commas(impl_->sum.issues);
    if (impl_->sum.skipped_cloud) s += L". Online only, not compared: " + with_commas(impl_->sum.skipped_cloud);
    return s;
}

// ---- Finding them ----------------------------------------------------------

// Tells about progress a few times a second, whatever the engine does.
template <class Session, class OnUpdate>
static void watch(Session &session, const Cancel &cancel, OnUpdate on_update) {
    for (int wait = 5;; wait = std::min(wait * 2, 200)) {
        if (cancelled(cancel)) session.cancel();
        if (on_update(session.poll())) return;
        Sleep(static_cast<DWORD>(wait));
    }
}

static std::shared_ptr<const dupes::FileList> file_list(const DupeSource &from, const Cancel &cancel) {
    auto list = std::make_shared<dupes::FileList>();
    const size_t n = from.known->count(from.min_size);
    std::vector<size_t> starts;
    starts.reserve(n);
    for (size_t i = 0; i < n && !cancelled(cancel); ++i) {
        const std::string path = to_utf8(from.known->index->path(from.known->files[i].id));
        starts.push_back(list->paths.size());
        list->paths.insert(list->paths.end(), path.c_str(), path.c_str() + path.size() + 1);
    }
    list->files.reserve(starts.size());
    for (size_t i = 0; i < starts.size(); ++i) list->files.push_back({list->paths.data() + starts[i], from.known->files[i].size});
    return list;
}

DupeScan find_duplicates(DupeSource from, const Cancel &cancel, const OnDupeProgress &progress) {
    DupeScan out;
    try {
        dupes::ScanRequest rq;
        rq.min_size = std::max<uint64_t>(from.min_size, 1);
        bool cut_short = false;
        if (from.known) {
            rq.files = file_list(from, cancel);
            cut_short = rq.files->files.size() < from.known->count(from.min_size);
            from.known.reset();                // and with it the index, which may be replaced meanwhile
        }
        else rq.root = to_utf8(from.folder);

        auto impl = std::make_unique<Duplicates::Impl>();
        impl->min_size = from.min_size;
        dupes::ScanSession session(std::move(rq));
        watch(session, cancel, [&](dupes::Update u) {
            impl->results.append(std::move(u.groups));
            if (u.progress && progress) {
                const dupe_progress &p = *u.progress;
                progress(p.stage == DUPE_STAGE_WALK     ? DupeProgress{DupeProgress::LISTING, p.files_done, 0, 0}
                         : p.stage == DUPE_STAGE_SAMPLE ? DupeProgress{DupeProgress::SAMPLING, p.files_done, p.files_total, 0}
                         : DupeProgress{DupeProgress::HASHING, p.bytes_done, p.bytes_total, impl->results.groups().size()});
            }
            if (!u.finished) return false;
            if (*u.finished) {
                impl->sum = (*u.finished)->summary;
                impl->any = !impl->results.groups().empty();
                out.stopped = impl->stopped = (*u.finished)->cancelled || cut_short;
                out.found = std::make_shared<Duplicates>(std::move(impl));
            } else {
                out.message = u.finished->error() == dupes::ScanError::out_of_memory
                    ? L"There is not enough memory for so many files. Choose a larger minimum size." : L"This folder cannot be read.";
            }
            return true;
        });
    } catch (const std::system_error &) {
        out.message = L"Windows could not start the comparison.";
    } catch (const std::exception &) {
        out.found = nullptr;
        out.message = L"There is not enough memory for so many files. Choose a larger minimum size.";
    }
    return out;
}

// ---- Choosing and recycling ------------------------------------------------

std::vector<uint32_t> Duplicates::all_but_one(const Listing &shown, bool newest) const {
    std::vector<uint32_t> out;
    if (shown.kind != Listing::DUPLICATES || impl_->busy) return out;
    const auto &l = static_cast<const DupeListing &>(shown);
    if (l.revision != impl_->revision) return out;
    dupes::Results &r = impl_->results;
    r.select_all_but(newest ? dupes::Keep::newest : dupes::Keep::oldest);
    for (uint32_t i = 0; i < l.count(); ++i) if (r.selected(l.at(i).group, l.at(i).file)) out.push_back(i);
    r.clear_selection();
    return out;
}

Duplicates::Choice Duplicates::choose(const Listing &shown, const std::vector<uint32_t> &rows) {
    Choice c;
    if (shown.kind != Listing::DUPLICATES || impl_->busy) return c;
    const auto &l = static_cast<const DupeListing &>(shown);
    if (l.revision != impl_->revision) return c;
    dupes::Results &r = impl_->results;
    r.clear_selection();
    std::set<uint32_t> whole;
    for (uint32_t i : rows) {
        const Row &row = l.at(i);
        if (r.note(row.group, row.file) != FileNote::none) c.refused++;
        else if (!r.select(row.group, row.file, true)) whole.insert(row.group);
    }
    c.whole_groups = whole.size();
    if (!whole.empty()) r.clear_selection();
    c.files = static_cast<size_t>(r.selected_files());
    c.bytes = r.selected_bytes();
    return c;
}

std::shared_ptr<const RecycleWork> Duplicates::work() {
    if (impl_->busy || impl_->results.selected_files() == 0) return nullptr;
    impl_->busy = true;
    return std::make_shared<const RecycleWork>(RecycleWork{impl_->results.jobs()});
}

RecycleOutcome recycle_duplicates(const RecycleWork &work, const Cancel &cancel, const OnDupeProgress &progress) {
    RecycleOutcome out;
    auto reports = std::make_shared<RecycleOutcome::Reports>();
    std::map<std::pair<size_t, size_t>, const std::string *> paths;
    for (const dupes::RecycleJob &j : work.jobs) for (const auto &t : j.targets) paths[{j.group, t.file}] = &t.info.path;
    reports->asked = paths.size();
    reports->list.reserve(paths.size());       // what was done must not be lost for lack of memory
    out.changes.reserve(paths.size());
    try {
        dupes::RecycleSession session(work.jobs);
        watch(session, cancel, [&](dupes::RecycleUpdate u) {
            for (dupes::RecycleReport &r : u.reports) {
                if (r.status == RecycleStatus::recycled && !r.bin_path.empty()) {
                    out.changes.push_back({Change::RECYCLED, to_wide(*paths[{r.group, r.file}]), to_wide(r.bin_path)});
                }
                reports->list.push_back(std::move(r));
            }
            if (progress && !u.reports.empty()) progress({DupeProgress::RECYCLING, reports->list.size(), reports->asked, 0});
            if (!u.finished) return false;
            out.stopped = *u.finished == dupes::RecycleEnd::cancelled;
            reports->out_of_memory = *u.finished == dupes::RecycleEnd::out_of_memory;
            return true;
        });
    } catch (const std::system_error &) {
        reports->not_started = true;
    } catch (const std::exception &) {
        reports->out_of_memory = true;
    }
    out.reports = std::move(reports);
    return out;
}

std::wstring Duplicates::apply(const RecycleOutcome &done) {
    impl_->busy = false;
    impl_->revision++;
    uint64_t recycled = 0, changed = 0, guarded = 0, stuck = 0;
    for (const dupes::RecycleReport &r : done.reports->list) {
        switch (r.status) {
            case RecycleStatus::recycled:       ++recycled; break;
            case RecycleStatus::changed:
            case RecycleStatus::no_copy_left:   ++changed; break;
            case RecycleStatus::protected_file: ++guarded; break;
            case RecycleStatus::not_recyclable:
            case RecycleStatus::failed:         ++stuck; break;
        }
    }
    const uint64_t freed = impl_->results.apply(done.reports->list);
    if (done.reports->not_started) return L"Windows could not start moving the files. Nothing was changed.";
    std::wstring s = L"Moved to the Recycle Bin: " + files_text(recycled);
    if (recycled < done.reports->asked) s += L" of " + with_commas(done.reports->asked);
    if (done.stopped) s += L", then stopped";
    s += L".";
    if (freed) s += L" Emptying it frees " + size_text(freed) + L".";
    if (changed) s += L" Left alone, because the file or its last copy has changed: " + with_commas(changed) + L".";
    if (guarded) s += L" Left alone, because they belong to Windows or a program: " + with_commas(guarded) + L".";
    if (stuck) s += L" In use, or too large for the Recycle Bin: " + with_commas(stuck) + L".";
    if (done.reports->out_of_memory) s += L" There was not enough memory to go on.";
    return s;
}

// ---- Keeping up with the disk ----------------------------------------------

std::shared_ptr<const DupeCheck> Duplicates::check() const {
    if (impl_->busy) return nullptr;
    auto c = std::make_shared<DupeCheck>();
    const std::vector<dupes::Group> &groups = impl_->results.groups();
    for (size_t g = 0; g < groups.size(); ++g) {
        for (size_t f = 0; f < groups[g].files.size(); ++f) {
            c->files.push_back({g, f, to_wide(groups[g].files[f].path), groups[g].size, groups[g].files[f].mtime});
        }
    }
    return c;
}

std::shared_ptr<const DupeCheck> check_duplicates(const DupeCheck &files, const Cancel &cancel) {
    auto out = std::make_shared<DupeCheck>();
    std::map<std::wstring, bool> roots;        // whether the drive is there at all
    for (const DupeCheck::File &f : files.files) {
        if (cancelled(cancel)) break;
        WIN32_FILE_ATTRIBUTE_DATA d;
        DupeCheck::File now = f;
        if (GetFileAttributesExW(long_path(f.path).c_str(), GetFileExInfoStandard, &d)) {
            const uint64_t size = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
            const auto mtime = static_cast<int64_t>((static_cast<uint64_t>(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime);
            if (size == f.size && mtime == f.mtime) continue;
            now.now = RecycleStatus::changed;
        } else {
            const DWORD e = GetLastError();
            if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) continue;
            const std::wstring root = f.path.substr(0, root_length(f.path));
            const auto [it, first] = roots.try_emplace(root, false);
            if (first) it->second = GetFileAttributesW(long_path(root).c_str()) != INVALID_FILE_ATTRIBUTES;
            if (!it->second) continue;         // unplugged, not deleted
            now.now = RecycleStatus::recycled;
        }
        out->files.push_back(std::move(now));
    }
    return out;
}

bool Duplicates::apply(const DupeCheck &checked) {
    if (impl_->busy) return false;
    std::vector<dupes::RecycleReport> reports;
    const std::vector<dupes::Group> &groups = impl_->results.groups();
    for (const DupeCheck::File &f : checked.files) {
        // The groups may have moved up since the question was asked.
        if (f.group >= groups.size() || f.file >= groups[f.group].files.size() ||
            groups[f.group].files[f.file].path != to_utf8(f.path)) continue;
        if (f.now == RecycleStatus::changed && impl_->results.note(f.group, f.file) == FileNote::changed) continue;
        reports.push_back({f.group, f.file, f.now});
    }
    if (reports.empty()) return false;
    impl_->results.apply(reports);
    impl_->revision++;
    return true;
}

bool Duplicates::follow(const std::vector<Change> &changes) {
    if (impl_->busy) return false;
    std::map<std::wstring, const Change *> by_path;
    for (const Change &c : changes) if (c.type != Change::CREATED) by_path[c.from] = &c;
    if (by_path.empty()) return false;
    bool any = false;
    std::vector<dupes::RecycleReport> gone;
    const std::vector<dupes::Group> &groups = impl_->results.groups();
    for (size_t g = 0; g < groups.size(); ++g) {
        for (size_t f = 0; f < groups[g].files.size(); ++f) {
            const std::wstring path = to_wide(groups[g].files[f].path);
            for (std::wstring p = path; !p.empty(); p = parent_path(p)) {      // or a folder it was in
                const auto it = by_path.find(p);
                if (it == by_path.end()) continue;
                any = true;
                if (it->second->type == Change::RECYCLED) gone.push_back({g, f, RecycleStatus::recycled});
                else impl_->results.set_path(g, f, to_utf8(it->second->to + path.substr(p.size())));
                break;
            }
        }
    }
    if (!any) return false;
    impl_->results.apply(gone);
    impl_->revision++;
    return true;
}
