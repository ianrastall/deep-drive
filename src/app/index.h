// The search index: finds files anywhere on the indexed drives, and knows how much
// each folder holds. It is not the source of what a pane shows when browsing.
//
// Each drive has an index file of its own, and what changed since (see overlay.h).
#pragma once
#include "listing.h"

class SearchIndex;
using IndexPtr = std::shared_ptr<const SearchIndex>;
struct fdb_build_data;

class SearchIndex {
public:
    static IndexPtr open(const std::wstring &file, std::wstring *error = nullptr);
    static IndexPtr from_memory(fdb_build_data *data);          // takes over what it holds
    ~SearchIndex();
    SearchIndex(const SearchIndex &) = delete;
    SearchIndex &operator=(const SearchIndex &) = delete;

    const fdb_index_t *get() const { return ix_; }
    const fdb_info_t  &info() const { return info_; }

    // Read all of it, looking for damage. Can take seconds.
    fdb_status_t check(const Cancel &cancel) const;

    // The file was replaced while this copy was in use: delete it once unused.
    void delete_when_done(std::wstring file) const { doomed_ = std::move(file); }
private:
    SearchIndex() = default;
    fdb_index_t *ix_ = nullptr;
    fdb_info_t   info_ = {};
    mutable std::wstring doomed_;
};

// Which entries no longer apply: one bit each.
using BitsPtr = std::shared_ptr<const std::vector<uint64_t>>;

enum class IndexState {
    CATCHING_UP,                               // looking at what changed while Deep Drive was not running
    LIVE,
    AS_MADE,                                   // too old to be kept up to date
    MISSED,                                    // live, but changes from before were lost
};

struct DriveIndex {
    std::wstring root;                         // "D:\\", or the one folder indexed
    IndexPtr     base;
    BitsPtr      hidden;                       // may be null
    IndexPtr     recent;                       // may be null
    IndexState   state = IndexState::AS_MADE;
    uint32_t     count = 0;                    // entries that apply
};

// All drives at one moment. Never changes once made, so a search can use it for as long
// as it likes. Every entry has one ID here.
class IndexSet {
public:
    explicit IndexSet(std::vector<DriveIndex> drives);

    struct Part {
        const DriveIndex  *drive;
        const SearchIndex *index;
        const uint64_t    *hidden;
        uint32_t           first;
    };
    const std::vector<DriveIndex> &drives() const { return drives_; }
    const std::vector<Part>       &parts() const { return parts_; }
    const std::vector<fdb_part_t> &sort_parts() const { return sort_parts_; }
    const DriveIndex *drive_of(const std::wstring &path) const;       // null if not indexed

    const Part &part_of(uint32_t id) const;
    bool         entry(uint32_t id, fdb_entry_view_t &v) const;
    std::wstring path(uint32_t id) const;
    uint32_t     find(const std::wstring &path) const;                // FDB_NO_PARENT if not there
private:
    std::vector<DriveIndex> drives_;
    std::vector<Part>       parts_;
    std::vector<fdb_part_t> sort_parts_;
};

// Put `fresh` in place of `current`, even while searches still read the old file.
bool replace_index_file(const std::wstring &fresh, const std::wstring &current, const IndexPtr &in_use);
// Undo or tidy a replacement that was interrupted.
void recover_index_file(const std::wstring &current);

struct SearchRequest {
    std::wstring      text;
    bool              ignore_case = true, name_only = false;
    std::wstring      inside;                  // folder to search in, empty = everywhere
    fdb_type_filter_t type = FDB_TYPE_ANY;
    std::string       extensions;
    bool              by_size = false;
    fdb_u64           min_size = 0, max_size = 0;
    bool              by_date = false;
    fdb_u32           min_date = 0, max_date = 0;   // modified, seconds since 1970
};

struct SearchOutcome {
    ListingPtr   listing;                      // null if it failed
    std::wstring message;                      // why
    bool         clear = false;                // the rows on screen no longer apply
    bool         damaged = false;              // an index is
    IndexPtr     culprit;                      // that one, if known
    bool         not_indexed = false;          // the folder to search in is not there
};
SearchOutcome run_search(const IndexSetPtr &index, const SearchRequest &rq, Order order, const Cancel &cancel);

// Files that share their size with another one, largest first. All others have no copy.
struct Candidates {
    struct File { uint64_t size; uint32_t id; };
    IndexSetPtr       index;
    std::vector<File> files;
    size_t count(uint64_t min_size) const;     // that are at least so large
};
// Among what `rq` finds. The outcome has no listing; a message or `damaged` if it failed.
SearchOutcome find_candidates(const IndexSetPtr &index, SearchRequest rq, const Cancel &cancel, Candidates &found);

// What a search listing's row IDs belong to.
IndexSetPtr index_of(const Listing &search_listing);

uint64_t filetime_of(uint32_t unix_seconds);    // 0 stays 0
