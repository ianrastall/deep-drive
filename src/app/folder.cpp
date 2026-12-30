#include "listing.h"
#include "index.h"
#include "paths.h"
#include "text.h"

#include <algorithm>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

// ---- Reading ---------------------------------------------------------------

static uint64_t ticks(const FILETIME &f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

// Number the rows in name order once ("file2" before "file10"), so that every
// later sort only compares integers.
static void rank_names(FolderData &d) {
    struct Key { uint32_t at, row; };
    std::vector<Key> keys(d.rows.size());
    std::vector<char> pool;
    pool.reserve(d.names.size() * 4);
    for (uint32_t i = 0; i < d.rows.size(); ++i) {
        std::wstring_view n = d.name(d.rows[i]);
        const DWORD how = LCMAP_SORTKEY | LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS;
        size_t at = pool.size();
        int room = static_cast<int>(n.size()) * 8 + 64;
        pool.resize(at + static_cast<size_t>(room));
        int len = LCMapStringEx(LOCALE_NAME_USER_DEFAULT, how, n.data(), static_cast<int>(n.size()),
                                reinterpret_cast<LPWSTR>(pool.data() + at), room, nullptr, nullptr, 0);
        if (len <= 0) {
            room = LCMapStringEx(LOCALE_NAME_USER_DEFAULT, how, n.data(), static_cast<int>(n.size()),
                                 nullptr, 0, nullptr, nullptr, 0);
            pool.resize(at + static_cast<size_t>(std::max(room, 1)));
            len = room > 0 ? LCMapStringEx(LOCALE_NAME_USER_DEFAULT, how, n.data(), static_cast<int>(n.size()),
                                           reinterpret_cast<LPWSTR>(pool.data() + at), room, nullptr, nullptr, 0) : 0;
        }
        if (len <= 0) { len = 1; pool[at] = '\0'; }
        pool.resize(at + static_cast<size_t>(len));
        keys[i] = {static_cast<uint32_t>(at), i};
    }
    std::sort(keys.begin(), keys.end(), [&](const Key &a, const Key &b) {
        int c = strcmp(pool.data() + a.at, pool.data() + b.at);
        return c ? c < 0 : d.name(d.rows[a.row]) < d.name(d.rows[b.row]);
    });
    for (uint32_t r = 0; r < keys.size(); ++r) d.rows[keys[r].row].name_rank = r;
}

DWORD read_folder(const std::wstring &path, const Cancel &cancel, FolderData &out) {
    out = FolderData();
    out.path = path;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(join_path(long_path(path), L"*").c_str(), FindExInfoBasic, &fd,
                                FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        // An empty drive root has not even "." in it.
        return e == ERROR_FILE_NOT_FOUND && path.size() == root_length(path) ? 0 : e;
    }
    DWORD error = 0;
    do {
        if (cancelled(cancel)) { error = ERROR_CANCELLED; break; }
        const wchar_t *n = fd.cFileName;
        if (n[0] == L'.' && (n[1] == L'\0' || (n[1] == L'.' && n[2] == L'\0'))) continue;
        FolderRow r;
        r.name_at    = static_cast<uint32_t>(out.names.size());
        r.name_len   = static_cast<uint16_t>(wcslen(n));
        r.attributes = fd.dwFileAttributes;
        r.modified   = ticks(fd.ftLastWriteTime);
        r.created    = ticks(fd.ftCreationTime);
        r.accessed   = ticks(fd.ftLastAccessTime);
        r.size       = r.folder() ? FDB_SIZE_UNKNOWN
                                  : (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        out.names.append(n, r.name_len + 1u);
        out.rows.push_back(r);
    } while (FindNextFileW(h, &fd));
    if (!error) {
        error = GetLastError();
        if (error == ERROR_NO_MORE_FILES) error = 0;
    }
    FindClose(h);
    if (error) return error;
    rank_names(out);
    for (const FolderRow &r : out.rows) {
        if (r.size == FDB_SIZE_UNKNOWN) out.total_complete = false;
        else out.total += r.size;
    }
    return 0;
}

void add_index_sizes(FolderData &d, const IndexSetPtr &index) {
    const DriveIndex *drive = index ? index->drive_of(d.path) : nullptr;
    if (!drive || !drive->base->info().has_sizes) return;
    const std::string path = to_utf8(d.path);
    std::unordered_map<std::string_view, uint64_t> sizes;
    bool there = false;
    for (const IndexSet::Part &p : index->parts()) {
        const fdb_index_t *ix = p.index->get();
        uint32_t dir = 0, first = 0, n = 0;
        if (p.drive != drive || fdb_find_by_path(ix, path.c_str(), &dir) != FDB_OK ||
            fdb_get_children_range(ix, dir, &first, &n) != FDB_OK) continue;
        there = true;
        for (uint32_t id = first; id < first + n; ++id) {
            fdb_entry_view_t v;
            if (p.hidden && (p.hidden[id >> 6] >> (id & 63) & 1)) continue;
            if (fdb_get_entry(ix, id, &v) == FDB_OK && (v.flags & FDB_ENTRY_DIR)) {
                sizes.emplace(std::string_view(v.name, v.name_len), v.size);
            }
        }
    }
    if (!there) return;
    d.total = 0;
    d.total_complete = true;
    for (FolderRow &r : d.rows) {
        if (r.folder()) {
            auto it = sizes.find(to_utf8(d.name(r)));
            if (it != sizes.end()) r.size = it->second;
        }
        if (r.size == FDB_SIZE_UNKNOWN) d.total_complete = false;
        else d.total += r.size;
    }
}

bool same_index_size(const std::wstring &folder, const IndexSetPtr &a, const IndexSetPtr &b) {
    auto size = [&](const IndexSetPtr &index) {
        fdb_entry_view_t v;
        const uint32_t id = index ? index->find(folder) : FDB_NO_PARENT;
        return id != FDB_NO_PARENT && index->entry(id, v) ? v.size : FDB_SIZE_UNKNOWN;
    };
    return a == b || size(a) == size(b);
}

// ---- Folder listing --------------------------------------------------------

static std::wstring_view extension(std::wstring_view name) {
    size_t dot = name.rfind(L'.');
    return dot == std::wstring_view::npos || dot == 0 ? std::wstring_view() : name.substr(dot + 1);
}

// Asking Windows takes a while, and a folder has few kinds of file.
std::wstring type_name(std::wstring_view file_name) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static auto &known = *new std::unordered_map<std::wstring, std::wstring>;
    std::wstring ext(extension(file_name));
    if (ext.empty() || ext.size() > 15) return L"File";
    CharUpperBuffW(ext.data(), static_cast<DWORD>(ext.size()));
    {
        Lock l(lock);
        auto it = known.find(ext);
        if (it != known.end()) return it->second;
    }
    wchar_t buf[256];
    DWORD n = 256;
    std::wstring type = SUCCEEDED(AssocQueryStringW(ASSOCF_INIT_IGNOREUNKNOWN, ASSOCSTR_FRIENDLYDOCNAME, (L"." + ext).c_str(), nullptr, buf, &n)) && buf[0]
        ? std::wstring(buf) : ext + L" File";
    Lock l(lock);
    if (known.size() < 4096) known.emplace(std::move(ext), type);
    return type;
}

template <class T>
static auto compare_field(T FolderRow::*f) {
    return [f](const FolderRow &a, const FolderRow &b) { return a.*f < b.*f ? -1 : a.*f > b.*f ? 1 : 0; };
}

namespace {
class FolderListing final : public Listing {
public:
    FolderListing(std::shared_ptr<const FolderData> data, Order o) : Listing(FOLDER), data_(std::move(data)) {
        order = o;
        const bool by_name = order.column == COL_NAME || order.column == COL_FOLDER || order.column == COL_PATH;
        const std::vector<FolderRow> &rows = data_->rows;
        view_.resize(rows.size());
        std::iota(view_.begin(), view_.end(), 0u);
        const bool down = order.descending;
        // Folders lead, as in Explorer, except by size: there the point is to see
        // what is using the space, folder or file.
        auto by = [&](auto &&compare, bool folders_first) {
            std::sort(view_.begin(), view_.end(), [&](uint32_t x, uint32_t y) {
                const FolderRow &a = rows[x], &b = rows[y];
                if (folders_first && a.folder() != b.folder()) return a.folder();
                int c = compare(a, b);
                if (c) return down ? c > 0 : c < 0;
                return down && by_name ? a.name_rank > b.name_rank : a.name_rank < b.name_rank;
            });
        };
        switch (order.column) {
            case COL_SIZE:
                std::sort(view_.begin(), view_.end(), [&](uint32_t x, uint32_t y) {
                    const FolderRow &a = rows[x], &b = rows[y];
                    bool ua = a.size == FDB_SIZE_UNKNOWN, ub = b.size == FDB_SIZE_UNKNOWN;
                    if (ua != ub) return ub;                       // unknown sizes last
                    if (a.size != b.size) return down ? a.size > b.size : a.size < b.size;
                    return a.name_rank < b.name_rank;
                });
                break;
            case COL_TYPE: {
                std::unordered_map<std::wstring_view, std::wstring> types;
                std::vector<const std::wstring *> of(rows.size());
                for (size_t i = 0; i < rows.size(); ++i) {
                    auto [it, added] = types.try_emplace(extension(data_->name(rows[i])));
                    if (added) it->second = type_name(data_->name(rows[i]));
                    of[i] = &it->second;
                }
                by([&](const FolderRow &a, const FolderRow &b) {
                    if (a.folder()) return 0;
                    const std::wstring &x = *of[static_cast<size_t>(&a - rows.data())], &y = *of[static_cast<size_t>(&b - rows.data())];
                    return CompareStringOrdinal(x.data(), static_cast<int>(x.size()),
                                                y.data(), static_cast<int>(y.size()), TRUE) - CSTR_EQUAL;
                }, true);
                break;
            }
            case COL_EXTENSION:
                by([&](const FolderRow &a, const FolderRow &b) {
                    if (a.folder()) return 0;
                    std::wstring_view x = extension(data_->name(a)), y = extension(data_->name(b));
                    return CompareStringOrdinal(x.data(), static_cast<int>(x.size()),
                                                y.data(), static_cast<int>(y.size()), TRUE) - CSTR_EQUAL;
                }, true);
                break;
            case COL_MODIFIED:   by(compare_field(&FolderRow::modified), true); break;
            case COL_CREATED:    by(compare_field(&FolderRow::created), true); break;
            case COL_ACCESSED:   by(compare_field(&FolderRow::accessed), true); break;
            case COL_ATTRIBUTES: by(compare_field(&FolderRow::attributes), true); break;
            default:
                by([](const FolderRow &, const FolderRow &) { return 0; }, true);
        }
    }
    uint32_t count() const override { return static_cast<uint32_t>(view_.size()); }
    RowView row(uint32_t i, std::wstring &) const override {
        const FolderRow &r = at(i);
        RowView v;
        v.name = data_->name(r);
        v.size = r.size;
        v.modified = r.modified;
        v.created = r.created;
        v.accessed = r.accessed;
        v.attributes = r.attributes;
        v.folder = r.folder();
        return v;
    }
    std::wstring path(uint32_t i) const override { return join_path(data_->path, data_->name(at(i))); }
    RowKey key(uint32_t i) const override { return {std::wstring(data_->name(at(i))), FDB_NO_PARENT}; }
    int64_t find(const RowKey &k) const override {
        if (k.name.empty()) return -1;
        int64_t loose = -1;
        for (uint32_t i = 0; i < view_.size(); ++i) {
            std::wstring_view n = data_->name(at(i));
            if (n == k.name) return i;
            if (loose < 0 && same_text(n, k.name)) loose = i;
        }
        return loose;
    }
    std::vector<uint32_t> find_all(const std::vector<RowKey> &keys) const override {
        std::unordered_set<std::wstring_view> want;
        for (const RowKey &k : keys) want.insert(k.name);
        std::vector<uint32_t> out;
        for (uint32_t i = 0; i < view_.size(); ++i) if (want.count(data_->name(at(i)))) out.push_back(i);
        return out;
    }
    uint64_t total_size() const override { return data_->total_complete ? data_->total : FDB_SIZE_UNKNOWN; }
    std::wstring summary() const override {
        std::wstring s = with_commas(count()) + (count() == 1 ? L" item" : L" items");
        if (count() == 0 || (!data_->total_complete && data_->total == 0)) return s;
        return s + (data_->total_complete ? L", total size " : L", files total ") + size_text(data_->total);
    }
    ListingPtr sorted(Order o, const Cancel &) const override { return std::make_shared<FolderListing>(data_, o); }
    bool same_rows(const Listing &o) const override {
        if (o.kind != FOLDER || !(o.order == order)) return false;
        const FolderData &b = *static_cast<const FolderListing &>(o).data_;
        return data_->path == b.path && data_->rows == b.rows && data_->names == b.names;
    }
private:
    const FolderRow &at(uint32_t i) const { return data_->rows[view_[i]]; }
    std::shared_ptr<const FolderData> data_;
    std::vector<uint32_t> view_;
};
}

ListingPtr make_folder_listing(std::shared_ptr<const FolderData> data, Order order) {
    return std::make_shared<FolderListing>(std::move(data), order);
}

// ---- This PC ---------------------------------------------------------------

std::vector<DriveInfo> read_drives() {
    std::vector<DriveInfo> out;
    wchar_t buf[512];
    DWORD len = GetLogicalDriveStringsW(511, buf);
    if (len > 511) len = 0;
    for (DWORD i = 0; i < len && buf[i]; i += static_cast<DWORD>(wcslen(&buf[i])) + 1) {
        DriveInfo d;
        d.root = &buf[i];
        std::wstring letter = L"(" + d.root.substr(0, 2) + L")";
        UINT type = GetDriveTypeW(d.root.c_str());
        if (type == DRIVE_REMOTE) {
            // Asking a disconnected server for its size can take most of a minute.
            wchar_t share[1024];
            DWORD n = 1024;
            d.type = L"Network";
            bool known = WNetGetConnectionW(d.root.substr(0, 2).c_str(), share, &n) == NO_ERROR;
            d.label = (known ? std::wstring(share) : std::wstring(L"Network drive")) + L" " + letter;
            out.push_back(std::move(d));
            continue;
        }
        if (type == DRIVE_NO_ROOT_DIR) continue;
        d.type = type == DRIVE_CDROM ? L"Disc" : type == DRIVE_REMOVABLE ? L"Removable" : L"Local disk";
        wchar_t name[128] = L"", fs[32] = L"";
        bool ready = GetVolumeInformationW(d.root.c_str(), name, 128, nullptr, nullptr, nullptr, fs, 32) != 0;
        d.file_system = fs;
        d.label = (name[0] ? std::wstring(name) : d.type) + L" " + letter;
        ULARGE_INTEGER avail, total;
        if (ready && GetDiskFreeSpaceExW(d.root.c_str(), &avail, &total, nullptr)) {
            d.total = total.QuadPart;
            d.avail = avail.QuadPart;
            d.free_text = size_text(avail.QuadPart) + L" free";
        } else {
            d.free_text = L"Not ready";
        }
        out.push_back(std::move(d));
    }
    return out;
}

namespace {
class DriveListing final : public Listing {
public:
    DriveListing(std::vector<DriveInfo> d, Order o) : Listing(DRIVES), drives_(std::move(d)) {
        order = o;
        std::stable_sort(drives_.begin(), drives_.end(), [&](const DriveInfo &a, const DriveInfo &b) {
            if (o.column == COL_SIZE && a.total != b.total) {
                if (a.total == FDB_SIZE_UNKNOWN || b.total == FDB_SIZE_UNKNOWN) return b.total == FDB_SIZE_UNKNOWN;
                return o.descending ? a.total > b.total : a.total < b.total;
            }
            return o.column == COL_NAME && o.descending ? a.root > b.root : a.root < b.root;
        });
    }
    uint32_t count() const override { return static_cast<uint32_t>(drives_.size()); }
    RowView row(uint32_t i, std::wstring &) const override {
        const DriveInfo &d = drives_[i];
        RowView v;
        v.name = d.label;
        v.size = d.total;
        v.folder = true;
        v.type_text = d.type.c_str();
        v.modified_text = d.free_text.c_str();
        return v;
    }
    std::wstring path(uint32_t i) const override { return drives_[i].root; }
    RowKey key(uint32_t i) const override { return {drives_[i].root, FDB_NO_PARENT}; }
    int64_t find(const RowKey &k) const override {
        for (size_t i = 0; i < drives_.size(); ++i) if (same_text(drives_[i].root, k.name)) return static_cast<int64_t>(i);
        return -1;
    }
    std::vector<uint32_t> find_all(const std::vector<RowKey> &keys) const override {
        std::vector<uint32_t> out;
        for (const RowKey &k : keys) if (int64_t i = find(k); i >= 0) out.push_back(static_cast<uint32_t>(i));
        return out;
    }
    std::wstring summary() const override {
        return with_commas(count()) + (count() == 1 ? L" drive" : L" drives");
    }
    ListingPtr sorted(Order o, const Cancel &) const override { return std::make_shared<DriveListing>(drives_, o); }
private:
    std::vector<DriveInfo> drives_;
};
}

ListingPtr make_drive_listing(std::vector<DriveInfo> drives, Order order) {
    return std::make_shared<DriveListing>(std::move(drives), order);
}
