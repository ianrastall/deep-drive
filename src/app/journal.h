// The change journal that Windows keeps of an NTFS drive: which folders had something
// change in them, also while Deep Drive was not running. Needs no administrator rights.
#pragma once
#include "base.h"

class Journal {
public:
    explicit Journal(const std::wstring &drive);
    explicit operator bool() const { return static_cast<bool>(volume_); }
    HANDLE volume() const { return volume_.get(); }

    enum Result {
        MORE,                                  // `folders` got some, and there may be more
        END,                                   // nothing more for now
        LOST,                                  // changes after `position` are no longer there
        FAILED
    };
    // Adds the file IDs of folders with changes after `position`, and moves it on.
    Result read(uint64_t id, uint64_t &position, std::vector<uint64_t> &folders);
    // Until something changes after `position`, looking twice a second. False if `stop` was set, or it failed.
    bool wait(uint64_t id, uint64_t position, HANDLE stop);
private:
    Handle volume_;
    uint64_t seen_ = 0;                        // where the journal ended when wait() last returned
    std::vector<uint64_t> buf_;
};
