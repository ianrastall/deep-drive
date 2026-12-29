// What changed on a drive since its index file was made.
//
// The index file never changes. Entries of it that are gone or different are marked as
// hidden, and what is there instead is kept here, together with every folder above it,
// so that folder totals and dates are right. An entry of the file that is not hidden is
// exactly as the file says, and so is its path.
//
// Changes are never applied from a report of what happened. A report only says which
// folder to look at; the folder is then read and compared, so a late, repeated or
// incomplete report does no harm.
#pragma once
#include "index.h"

#include <deque>
#include <unordered_map>
#include <unordered_set>

// A folder as it is on the disk now.
struct DiskFolder {
    struct Entry {
        uint64_t size = 0, ref = 0;            // ref: file ID, of folders
        uint32_t modified = 0, created = 0;    // seconds since 1970
        uint32_t name_at = 0, name_len = 0;
        bool     folder = false, hidden = false, link = false;
    };
    std::string        names;                  // UTF-8
    std::vector<Entry> entries;
    uint32_t modified = 0, created = 0;        // of the folder itself
    std::string_view name(const Entry &e) const { return {names.data() + e.name_at, e.name_len}; }
};

class FolderReader {
public:
    explicit FolderReader(const std::wstring &drive);
    enum Result { OK, GONE, UNREADABLE };
    Result by_ref(uint64_t ref, DiskFolder &out);
    Result by_path(const std::wstring &path, DiskFolder &out);
    HANDLE drive() const { return drive_.get(); }
private:
    Result read(Handle h, DiskFolder &out);
    Handle drive_;
    std::vector<uint64_t> buf_;
};

class Overlay {
public:
    explicit Overlay(IndexPtr base);

    // Whether folders are known by file ID (drives with a change journal) or by path.
    bool uses_refs() const { return uses_refs_; }
    void folder_changed(uint64_t ref) { if (queued_refs_.insert(ref).second) queue_.push_back({ref, {}, 0}); }
    void folder_changed(const std::string &path) { if (queued_paths_.insert(path).second) queue_.push_back({0, path, 0}); }

    // Look at the folders that changed, for about `ms`. False if some are left.
    bool settle(FolderReader &reader, DWORD ms, const std::atomic<bool> &stop);
    bool settled() const { return queue_.empty() && gone_.empty(); }

    // Compare the next folders of the whole drive with the disk. False when all are done.
    void start_check() { check_at_ = 0; }
    bool queue_check(uint32_t folders);

    bool take_changed() { return std::exchange(changed_, false); }
    bool damaged() const { return damaged_; }  // the index file is
    uint32_t added() const { return used_; }
    uint32_t hidden() const { return hidden_count_; }
    uint32_t count() const { return base_->info().entry_count - hidden_count_ + used_; }

    // For searching. `recent` is null if nothing was added.
    void publish(BitsPtr &hidden, IndexPtr &recent) const;

    // Base and changes as one new index file.
    fdb_status_t write_merged(const std::wstring &file, const fdb_build_opts_t *opts) const;

    // Everything before `position` in the drive's journal is included.
    uint64_t journal_id = 0, position = 0;
    bool     missed = false;                   // changes were lost since the index was made
    bool save(const std::wstring &file) const;
    bool load(const std::wstring &file);       // false, and nothing changes, if it does not belong to the base

private:
    static constexpr uint32_t NONE = 0xFFFFFFFFu;
    enum : uint8_t { FOLDER = 1, HIDDEN = 2, IN_PLACE = 4, USED = 8 };   // IN_PLACE: the base's children still apply
    struct Node {
        uint64_t size, ref;
        uint32_t modified, created;
        uint32_t parent, first, next, prev;
        uint32_t base;                         // the entry it replaces or was moved from
        uint32_t name_at;
        uint16_t name_len;
        uint8_t  flags;
        uint8_t  unused[5];
    };
    struct At { bool node = false; uint32_t id = NONE; explicit operator bool() const { return id != NONE; } };
    struct Child {
        At at;
        std::string name;
        uint64_t size, ref;
        uint32_t modified, created;
        uint8_t flags;                         // FOLDER, HIDDEN
    };
    struct Dirty { uint64_t ref; std::string path; int tries; };

    bool is_hidden(uint32_t id) const { return (bits_[id >> 6] >> (id & 63)) & 1; }
    void hide(uint32_t first, uint32_t n);
    void hide_tree(uint32_t id);
    bool entry(uint32_t id, fdb_entry_view_t &v) const;
    std::string_view name(const Node &n) const { return {names_.data() + n.name_at, n.name_len}; }
    std::vector<Child> children(At a) const;
    At   by_ref(uint64_t ref) const;
    At   by_path(const std::string &path) const;
    At   current(At a) const;                  // where it is now, none if gone or moved
    At   above(At a) const;
    std::wstring path(At a) const;
    uint32_t add(uint32_t parent, const Child &c, uint8_t more_flags, uint32_t base);
    uint32_t own(At a);                        // its node, made if there is none
    void add_total(uint32_t node, uint64_t delta);
    void remove(At a);
    void move(At from, uint32_t parent, const Child &as);
    void unlink(uint32_t node);
    bool merge(At folder, const DiskFolder &disk, bool force);
    static uint64_t key(At a) { return static_cast<uint64_t>(a.node) << 32 | a.id; }
    bool take_gone(At a);
    void index_nodes();
    void tidy();

    IndexPtr base_;
    bool     uses_refs_ = false, changed_ = false;
    mutable bool damaged_ = false;
    std::vector<uint64_t> bits_;
    uint32_t hidden_count_ = 0, used_ = 0;
    std::vector<Node> nodes_;
    std::string names_;
    uint32_t root_ = NONE;
    std::unordered_map<uint64_t, uint32_t> node_of_ref_;
    std::unordered_map<uint32_t, uint32_t> node_of_base_;
    std::deque<Dirty> queue_;
    std::unordered_set<uint64_t> queued_refs_;
    std::unordered_set<std::string> queued_paths_;
    std::unordered_set<uint64_t> gone_;        // to remove once nothing can turn out to have moved; see key()
    uint64_t check_at_ = ~0ull;
};
