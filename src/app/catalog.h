// All index files, one per drive, each opened and kept up to date by a thread of its own.
//
// In the index folder: D.fdb is drive D:, D.changes what changed since. A folder on a
// network is net-<hash>.fdb. If Deep Drive runs twice, only the first writes there.
#pragma once
#include "index.h"

#include <map>

// What a follower tells the window.
struct DriveUpdate {
    uint64_t     follower = 0;
    DriveIndex   drive;                        // no base: there is nothing to search (now)
    std::wstring problem;                      // why, if it is worth telling
};

class Follower;

class Catalog {
public:
    ~Catalog();
    // `old_file` is the one index of before 0.6.
    void init(std::wstring folder, std::wstring old_file);

    // Look for index files, and start on those not open yet: at the start, and when a
    // drive appears. `update_msg` is posted with a DriveUpdate.
    void open(HWND hwnd, UINT update_msg);
    void open() { open(hwnd_, msg_); }
    bool opening() const { return !entries_.empty(); }
    // True if what can be searched is different now.
    bool on_update(const DriveUpdate &u);
    const IndexSetPtr &set() const { return set_; }     // never null
    std::wstring problem() const;                        // the first there is, or empty

    bool may_write();                                    // not if another Deep Drive does
    // Where a new index of `target` is to be written, and putting it to use.
    std::wstring new_file(const std::wstring &target) const;
    bool install(const std::wstring &target);
    // What is indexed in the file that an index of `target` would go into, or empty.
    std::wstring indexed_there(const std::wstring &target) const;
    void give_up(const IndexPtr &damaged);

    bool release(HANDLE volume);                         // Windows wants to remove the drive
    void stop(DWORD ms);                                 // saves what changed
private:
    std::wstring file_of(const std::wstring &target) const;
    void start(const std::wstring &name, const std::wstring &file);
    void rebuild();
    static std::wstring name_of(const std::wstring &file);

    struct Entry {
        std::shared_ptr<Follower> follower;
        DriveIndex   drive;
        std::wstring problem;
    };
    HWND hwnd_ = nullptr;
    UINT msg_ = 0;
    std::wstring folder_, old_file_;
    Handle writer_;                                      // held while this process may write
    std::map<std::wstring, Entry> entries_;              // by file name without ".fdb"
    IndexSetPtr set_ = std::make_shared<const IndexSet>(std::vector<DriveIndex>());
};
