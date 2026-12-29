// Files with the same contents: finding them, and moving copies to the Recycle Bin.
//
// The index says which files share their size; the engine of Dupes (../../dupes) compares
// what is in them, and has the rules that keep at least one copy of everything. It throws
// exceptions, which stay inside duplicates.cpp.
#pragma once
#include "fileops.h"
#include "index.h"

struct DupeProgress {
    enum Stage { LISTING, SAMPLING, HASHING, RECYCLING } stage = LISTING;
    uint64_t done = 0, total = 0;              // files, or bytes when HASHING; no total when LISTING
    uint64_t groups = 0;                       // found so far
};
using OnDupeProgress = std::function<void(const DupeProgress &)>;   // a few times a second

class Duplicates;
using DuplicatesPtr = std::shared_ptr<Duplicates>;

struct DupeSource {
    std::shared_ptr<const Candidates> known;   // from the index
    std::wstring folder;                       // to be listed, if there are none
    uint64_t     min_size = 1;
};
struct DupeScan {
    DuplicatesPtr found;                       // null if it failed
    bool          stopped = false;             // so there may be more
    std::wstring  message;                     // why it failed
};
// Takes from seconds to hours, and only reads.
DupeScan find_duplicates(DupeSource from, const Cancel &cancel, const OnDupeProgress &progress);

struct RecycleOutcome;
struct RecycleWork;
struct DupeCheck;

// What was found. Belongs to the window's thread, which hands work on it to others.
class Duplicates {
public:
    struct Impl;
    explicit Duplicates(std::unique_ptr<Impl> impl);
    ~Duplicates();

    size_t       groups() const;
    ListingPtr   listing(Order order) const;   // sorted by group; the files of one stay together
    std::wstring summary() const;

    // The rows to select so that one file of each group stays: the newest, or the oldest.
    std::vector<uint32_t> all_but_one(const Listing &shown, bool newest) const;

    // Whether these rows may go. Files of Windows and of programs never do.
    struct Choice {
        size_t   files = 0, refused = 0;
        size_t   whole_groups = 0;             // of which no copy would stay: then nothing may go
        uint64_t bytes = 0;                    // that this frees
    };
    Choice choose(const Listing &shown, const std::vector<uint32_t> &rows);
    // What was chosen, for recycle_duplicates(). Until apply(), nothing else changes here.
    std::shared_ptr<const RecycleWork> work();
    std::wstring apply(const RecycleOutcome &done);        // says what happened

    // Whether the files are still as they were. The answer is null if one is under way.
    std::shared_ptr<const DupeCheck> check() const;
    bool apply(const DupeCheck &checked);                  // true if something is different
    bool follow(const std::vector<Change> &changes);       // likewise
private:
    std::unique_ptr<Impl> impl_;
};

struct RecycleOutcome {
    std::vector<Change> changes;               // for undoing
    bool stopped = false;
    struct Reports;
    std::shared_ptr<const Reports> reports;
};
// Checks each file and a copy that stays once more, right before it goes. Never deletes for good.
RecycleOutcome recycle_duplicates(const RecycleWork &work, const Cancel &cancel, const OnDupeProgress &progress);

// Looks at sizes and dates only.
std::shared_ptr<const DupeCheck> check_duplicates(const DupeCheck &files, const Cancel &cancel);
