// What a pane shows. A listing never changes once made, so it can be built on a
// background thread and handed to the window; a refresh or a new sort order
// makes a new one.
#pragma once
#include "base.h"
#include "jobs.h"

enum Column {
    COL_NAME, COL_SIZE, COL_TYPE, COL_MODIFIED, COL_FOLDER, COL_CREATED, COL_ACCESSED, COL_EXTENSION,
    COL_ATTRIBUTES, COL_PATH,
    // Read from inside the file by the details helper
    COL_DISK_SIZE, COL_OWNER, COL_TITLE, COL_SUBJECT, COL_AUTHORS, COL_TAGS, COL_COMMENTS, COL_RATING, COL_PAGES,
    COL_DIMENSIONS, COL_TAKEN, COL_CAMERA, COL_LENGTH, COL_FRAME_W, COL_FRAME_H, COL_BITRATE, COL_ARTIST, COL_ALBUM,
    COL_TRACK, COL_GENRE, COL_YEAR, COL_DESCRIPTION, COL_VERSION, COL_COMPANY, COL_PRODUCT, COL_LINK,
    COL_COUNT
};

struct Order {
    int  column = COL_NAME;
    bool descending = false;
    bool operator==(const Order &) const = default;
};

struct RowView {
    std::wstring_view name;                    // followed by a NUL
    uint64_t       size = FDB_SIZE_UNKNOWN;
    uint64_t       modified = 0, created = 0, accessed = 0;   // FILETIME, 0 = unknown
    uint32_t       attributes = 0;
    bool           folder = false;
    const wchar_t *type_text = nullptr;        // instead of the usual text
    const wchar_t *modified_text = nullptr;
};

// Identifies a row across refreshes and sorts.
struct RowKey {
    std::wstring name;                         // of search results, the path
    uint32_t     id = FDB_NO_PARENT;           // search results only, and what the ID belongs to
    const void  *from = nullptr;
    bool empty() const { return name.empty(); }
};

class Listing {
public:
    virtual ~Listing() = default;
    virtual uint32_t     count() const = 0;
    virtual RowView      row(uint32_t i, std::wstring &scratch) const = 0;
    virtual std::wstring path(uint32_t i) const = 0;
    virtual RowKey       key(uint32_t i) const = 0;
    virtual uint32_t     id(uint32_t) const { return FDB_NO_PARENT; }   // search results only
    virtual int64_t      find(const RowKey &key) const = 0;       // -1 if absent
    virtual std::vector<uint32_t> find_all(const std::vector<RowKey> &keys) const = 0;
    virtual std::wstring summary() const = 0;
    virtual uint64_t     total_size() const { return FDB_SIZE_UNKNOWN; }
    // Null if cancelled, or if the index the rows come from turns out to be damaged.
    virtual std::shared_ptr<const Listing> sorted(Order order, const Cancel &cancel = {}) const = 0;
    virtual bool         same_rows(const Listing &) const { return false; }
    struct Look { bool shaded = false, dim = false; };
    virtual Look         look(uint32_t) const { return {}; }

    // Identifies the class without RTTI.
    enum Kind { FOLDER, DRIVES, SEARCH, DUPLICATES };
    const Kind kind;
    Order      order;
protected:
    explicit Listing(Kind k) : kind(k) {}
};
using ListingPtr = std::shared_ptr<const Listing>;

// ---- Live folders ----------------------------------------------------------

struct FolderRow {
    uint64_t size = 0, modified = 0, created = 0, accessed = 0;
    uint32_t name_at = 0, name_rank = 0;
    uint32_t attributes = 0;
    uint16_t name_len = 0;
    bool folder() const { return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0; }
    // Reading a file can change `accessed`, which is not worth a repaint.
    bool operator==(const FolderRow &o) const {
        return size == o.size && modified == o.modified && created == o.created && name_at == o.name_at &&
               name_rank == o.name_rank && attributes == o.attributes && name_len == o.name_len;
    }
};

struct FolderData {
    std::wstring           path;
    std::wstring           names;              // each followed by a NUL
    std::vector<FolderRow> rows;
    uint64_t               total = 0;
    bool                   total_complete = true;   // false if a folder's size is unknown
    std::wstring_view name(const FolderRow &r) const { return {names.data() + r.name_at, r.name_len}; }
};

class IndexSet;
using IndexSetPtr = std::shared_ptr<const IndexSet>;

// Read a folder from disk. Returns a Windows error code, 0 for success.
std::wstring type_name(std::wstring_view file_name);   // of a file, e.g. "Text Document"
DWORD read_folder(const std::wstring &path, const Cancel &cancel, FolderData &out);

// Give subfolders the totals recorded in the index, where it has them.
void add_index_sizes(FolderData &data, const IndexSetPtr &index);
// Whether both know the same total for a folder.
bool same_index_size(const std::wstring &folder, const IndexSetPtr &a, const IndexSetPtr &b);

ListingPtr make_folder_listing(std::shared_ptr<const FolderData> data, Order order);

struct DriveInfo {
    std::wstring root, label, type, free_text, file_system;
    uint64_t     total = FDB_SIZE_UNKNOWN, avail = FDB_SIZE_UNKNOWN;
};
std::vector<DriveInfo> read_drives();
ListingPtr make_drive_listing(std::vector<DriveInfo> drives, Order order);
