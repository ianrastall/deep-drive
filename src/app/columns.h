#pragma once
#include "listing.h"

struct ColumnDef {
    int            id;
    const wchar_t *key;        // in file-db.ini
    const wchar_t *title;
    int            width;      // at 96 dpi
    bool           right;      // right-aligned
    const wchar_t *property;   // Windows property to read from the file, or null
};
const ColumnDef &column_def(int id);
bool column_is_property(int id);
bool column_sortable(int id, bool searching);

// A column on screen, in display order.
struct ShownColumn { int id; int width; };
std::vector<ShownColumn> default_columns();
std::wstring columns_to_text(const std::vector<ShownColumn> &c);
std::vector<ShownColumn> columns_from_text(std::wstring_view s);   // always has Name
std::wstring attributes_text(uint32_t attributes);
