#include "space.h"
#include "text.h"

#include <algorithm>

std::vector<DriveSpace> read_space(const std::vector<std::wstring> &roots, bool bins) {
    std::vector<DriveSpace> out;
    for (const std::wstring &root : roots) {
        DriveSpace s;
        s.root = root;
        ULARGE_INTEGER avail, total;
        if (GetDiskFreeSpaceExW(root.c_str(), &avail, &total, nullptr)) {
            s.avail = avail.QuadPart;
            s.total = total.QuadPart;
            SHQUERYRBINFO b = {};
            b.cbSize = sizeof(b);
            // A network drive has none, and asking may take long.
            if (bins && GetDriveTypeW(root.c_str()) != DRIVE_REMOTE && SUCCEEDED(SHQueryRecycleBinW(root.c_str(), &b))) {
                s.bin_read = true;
                s.bin_items = static_cast<uint64_t>(std::max<int64_t>(b.i64NumItems, 0));
                s.bin_bytes = static_cast<uint64_t>(std::max<int64_t>(b.i64Size, 0));
            }
        }
        out.push_back(std::move(s));
    }
    return out;
}

bool nearly_full(uint64_t avail, uint64_t total) { return total != FDB_SIZE_UNKNOWN && avail < total / 10; }

std::wstring room_text(uint64_t avail, uint64_t total) {
    return total == FDB_SIZE_UNKNOWN ? std::wstring(L"Not ready") : size_text(avail) + L" free of " + size_text(total);
}

std::wstring bin_text(uint64_t items, uint64_t bytes) {
    if (items == 0) return L"No items";
    return with_commas(items) + (items == 1 ? L" item, " : L" items, ") + size_text(bytes);
}

std::wstring drive_name(const DriveInfo &d) { return d.label.substr(0, d.label.rfind(L" (")); }

std::wstring empty_question(const std::vector<DriveSpace> &bins) {
    uint64_t items = 0, bytes = 0;
    size_t used = 0;
    std::wstring each, only;
    for (const DriveSpace &s : bins) {
        if (!s.bin_read || s.bin_items == 0) continue;
        used++;
        items += s.bin_items;
        bytes += s.bin_bytes;
        only = s.root.substr(0, 2);
        each += only + L"  " + bin_text(s.bin_items, s.bin_bytes) + L"\n";
    }
    if (items == 0) return {};
    std::wstring q = L"Empty the Recycle Bin" + (bins.size() == 1 ? L" of " + only : std::wstring()) + L"?\n\n" +
                     (items == 1 ? std::wstring(L"The item") : L"All " + with_commas(items) + L" items") + L" in it (" + size_text(bytes) +
                     L") will be deleted permanently. This cannot be undone.";
    return used > 1 || bins.size() > 1 ? q + L"\n\n" + each.substr(0, each.size() - 1) : q;
}

TileGrid fit_tiles(int n, int width, int height, const TileRule &r) {
    TileGrid best;
    if (n <= 0) return best;
    for (int rows = 1; rows <= n && rows * (r.min_h + r.gap) - r.gap <= height; ++rows) {
        const int cols = (n + rows - 1) / rows;
        const int w = std::min((width - (cols - 1) * r.gap) / cols, r.max_w);
        if (w < r.min_w || w <= best.w) continue;
        best = {cols, rows, w};
        if (w >= r.good_w) break;
    }
    return best;
}
