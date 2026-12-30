// How much room the drives have, what is in their Recycle Bins, and how the tiles that
// show it are arranged. The tiles themselves are in drivebar.cpp.
#pragma once
#include "base.h"
#include "listing.h"

struct DriveSpace {
    std::wstring root;
    uint64_t     avail = FDB_SIZE_UNKNOWN, total = FDB_SIZE_UNKNOWN;
    bool         bin_read = false;             // so the next two mean something
    uint64_t     bin_items = 0, bin_bytes = 0;
};
// Asks the disks, so never on the window's thread. `bins`: also look into the Recycle Bins.
std::vector<DriveSpace> read_space(const std::vector<std::wstring> &roots, bool bins);

// Under a tenth free, which is when File Explorer warns too.
bool nearly_full(uint64_t avail, uint64_t total);
std::wstring room_text(uint64_t avail, uint64_t total);        // "23.2 GB free of 1.81 TB"
std::wstring bin_text(uint64_t items, uint64_t bytes);         // "130 items, 47.4 GB"
std::wstring drive_name(const DriveInfo &d);                   // without the letter

// Question before emptying. Empty if there is nothing to delete.
std::wstring empty_question(const std::vector<DriveSpace> &bins);

struct TileGrid { int cols = 0, rows = 0, w = 0; };
struct TileRule { int gap, min_w, good_w, max_w, min_h; };
// The fewest rows in which `n` tiles are `good_w` wide, or else the widest ones that fit.
// No columns if they do not fit at all.
TileGrid fit_tiles(int n, int width, int height, const TileRule &rule);
