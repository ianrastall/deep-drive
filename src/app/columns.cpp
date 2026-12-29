#include "columns.h"
#include "text.h"

#include <algorithm>

static const ColumnDef k_columns[COL_COUNT] = {
    {COL_NAME,        L"name",        L"Name",             280, false, nullptr},
    {COL_SIZE,        L"size",        L"Size",              84, true,  nullptr},
    {COL_TYPE,        L"type",        L"Type",             130, false, nullptr},
    {COL_MODIFIED,    L"modified",    L"Date modified",    140, false, nullptr},
    {COL_FOLDER,      L"folder",      L"Folder",           360, false, nullptr},
    {COL_CREATED,     L"created",     L"Date created",     140, false, nullptr},
    {COL_ACCESSED,    L"accessed",    L"Date accessed",    140, false, nullptr},
    {COL_EXTENSION,   L"extension",   L"File extension",    90, false, nullptr},
    {COL_ATTRIBUTES,  L"attributes",  L"Attributes",        80, false, nullptr},
    {COL_PATH,        L"path",        L"Full path",        360, false, nullptr},
    {COL_DISK_SIZE,   L"disksize",    L"Size on disk",      90, true,  L"System.FileAllocationSize"},
    {COL_OWNER,       L"owner",       L"Owner",            160, false, L"System.FileOwner"},
    {COL_TITLE,       L"title",       L"Title",            200, false, L"System.Title"},
    {COL_SUBJECT,     L"subject",     L"Subject",          160, false, L"System.Subject"},
    {COL_AUTHORS,     L"authors",     L"Authors",          150, false, L"System.Author"},
    {COL_TAGS,        L"tags",        L"Tags",             140, false, L"System.Keywords"},
    {COL_COMMENTS,    L"comments",    L"Comments",         180, false, L"System.Comment"},
    {COL_RATING,      L"rating",      L"Rating",            80, false, L"System.Rating"},
    {COL_PAGES,       L"pages",       L"Pages",             60, true,  L"System.Document.PageCount"},
    {COL_DIMENSIONS,  L"dimensions",  L"Dimensions",       110, false, L"System.Image.Dimensions"},
    {COL_TAKEN,       L"taken",       L"Date taken",       140, false, L"System.Photo.DateTaken"},
    {COL_CAMERA,      L"camera",      L"Camera model",     140, false, L"System.Photo.CameraModel"},
    {COL_LENGTH,      L"length",      L"Length",            80, false, L"System.Media.Duration"},
    {COL_FRAME_W,     L"framewidth",  L"Frame width",       90, true,  L"System.Video.FrameWidth"},
    {COL_FRAME_H,     L"frameheight", L"Frame height",      90, true,  L"System.Video.FrameHeight"},
    {COL_BITRATE,     L"bitrate",     L"Bit rate",          80, true,  L"System.Audio.EncodingBitrate"},
    {COL_ARTIST,      L"artist",      L"Artist",           150, false, L"System.Music.Artist"},
    {COL_ALBUM,       L"album",       L"Album",            150, false, L"System.Music.AlbumTitle"},
    {COL_TRACK,       L"track",       L"Track number",      90, true,  L"System.Music.TrackNumber"},
    {COL_GENRE,       L"genre",       L"Genre",            110, false, L"System.Music.Genre"},
    {COL_YEAR,        L"year",        L"Year",              60, true,  L"System.Media.Year"},
    {COL_DESCRIPTION, L"description", L"File description", 180, false, L"System.FileDescription"},
    {COL_VERSION,     L"version",     L"File version",     110, false, L"System.FileVersion"},
    {COL_COMPANY,     L"company",     L"Company",          150, false, L"System.Company"},
    {COL_PRODUCT,     L"product",     L"Product name",     150, false, L"System.Software.ProductName"},
    {COL_LINK,        L"link",        L"Link target",      240, false, L"System.Link.TargetParsingPath"}
};

const ColumnDef &column_def(int id) { return k_columns[id >= 0 && id < COL_COUNT ? id : COL_NAME]; }
bool column_is_property(int id) { return column_def(id).property != nullptr; }

bool column_sortable(int id, bool searching) {
    if (column_is_property(id)) return false;
    if (!searching) return true;
    return id != COL_ACCESSED && id != COL_ATTRIBUTES;
}

std::vector<ShownColumn> default_columns() {
    std::vector<ShownColumn> c;
    for (int id : {COL_NAME, COL_SIZE, COL_TYPE, COL_MODIFIED}) c.push_back({id, column_def(id).width});
    return c;
}

std::wstring columns_to_text(const std::vector<ShownColumn> &c) {
    std::wstring s;
    for (const ShownColumn &x : c) {
        if (!s.empty()) s += L",";
        s += std::wstring(column_def(x.id).key) + L":" + std::to_wstring(x.width);
    }
    return s;
}

std::vector<ShownColumn> columns_from_text(std::wstring_view s) {
    std::vector<ShownColumn> out;
    while (!s.empty()) {
        std::wstring_view part = s.substr(0, s.find(L','));
        s.remove_prefix(std::min(part.size() + 1, s.size()));
        size_t colon = part.find(L':');
        std::wstring_view key = part.substr(0, colon);
        int width = 0;
        for (wchar_t ch : colon == std::wstring_view::npos ? std::wstring_view() : part.substr(colon + 1, 5)) {
            if (ch >= L'0' && ch <= L'9') width = width * 10 + (ch - L'0');
        }
        for (const ColumnDef &d : k_columns) {
            bool have = std::any_of(out.begin(), out.end(), [&](const ShownColumn &x) { return x.id == d.id; });
            if (!have && key == d.key) out.push_back({d.id, width >= 20 && width <= 4000 ? width : d.width});
        }
    }
    if (std::none_of(out.begin(), out.end(), [](const ShownColumn &x) { return x.id == COL_NAME; })) return default_columns();
    return out;
}

std::wstring attributes_text(uint32_t a) {
    static const struct { uint32_t bit; wchar_t letter; } k[] = {
        {FILE_ATTRIBUTE_READONLY, L'R'}, {FILE_ATTRIBUTE_HIDDEN, L'H'}, {FILE_ATTRIBUTE_SYSTEM, L'S'},
        {FILE_ATTRIBUTE_ARCHIVE, L'A'}, {FILE_ATTRIBUTE_COMPRESSED, L'C'}, {FILE_ATTRIBUTE_ENCRYPTED, L'E'},
        {FILE_ATTRIBUTE_REPARSE_POINT, L'L'}, {FILE_ATTRIBUTE_OFFLINE, L'O'}
    };
    std::wstring s;
    for (auto &x : k) if (a & x.bit) s += x.letter;
    return s;
}
