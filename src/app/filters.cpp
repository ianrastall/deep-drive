#include "app.h"
#include "text.h"

#include <ctime>

struct TypePreset { const wchar_t *label; fdb_type_filter_t filter; const char *extensions; const wchar_t *one = L""; };
static const TypePreset k_types[] = {
    {L"Any type",     FDB_TYPE_ANY,  ""},
    {L"Files only",   FDB_TYPE_FILE, ""},
    {L"Folders only", FDB_TYPE_DIR,  ""},
    {L"Pictures",     FDB_TYPE_FILE, "jpg jpeg png gif bmp webp heic heif avif tif tiff svg ico psd raw cr2 cr3 nef arw dng", L"picture"},
    {L"Videos",       FDB_TYPE_FILE, "mp4 mkv avi mov wmv webm flv m4v mpg mpeg ts m2ts vob 3gp ogv", L"video"},
    {L"Audio",        FDB_TYPE_FILE, "mp3 flac wav m4a aac ogg opus wma aiff alac ape mid midi", L"audio"},
    {L"Documents",    FDB_TYPE_FILE, "pdf doc docx odt rtf txt md xls xlsx ods csv ppt pptx odp epub mobi azw3 djvu", L"document"},
    {L"Archives",     FDB_TYPE_FILE, "zip 7z rar tar gz tgz bz2 xz zst cab iso img vhd vhdx vmdk wim", L"archive"},
    {L"Programs",     FDB_TYPE_FILE, "exe msi dll sys bat cmd ps1 com scr msix appx jar apk", L"program"},
    {L"Source code",  FDB_TYPE_FILE, "c h cpp hpp cc cs java kt py js jsx ts tsx go rs rb php swift lua sh sql html css json xml yaml yml toml", L"source code"}
};
static const wchar_t *const k_sizes[] = {
    L"Any size", L"> 1 MB", L"> 10 MB", L"> 100 MB", L"> 1 GB", L"> 10 GB",
    L"1 MB - 100 MB", L"< 100 KB", L"= 0"
};
static const wchar_t *const k_dates[] = {
    L"Any date", L"Today", L"Yesterday", L"This week", L"Last 7 days", L"This month", L"Last 30 days", L"This year", L"Last year"
};

const wchar_t *any_type_label() { return k_types[0].label; }
const wchar_t *any_size_label() { return k_sizes[0]; }
const wchar_t *any_date_label() { return k_dates[0]; }

void fill_filter_combos(HWND type, HWND size, HWND date) {
    for (const TypePreset &t : k_types) SendMessageW(type, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t.label));
    for (const wchar_t *s : k_sizes) SendMessageW(size, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
    for (const wchar_t *d : k_dates) SendMessageW(date, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d));
}

std::wstring kind_of(std::wstring_view name) {
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring_view::npos || dot + 1 == name.size()) return {};
    std::wstring ext(name.substr(dot + 1));
    CharLowerBuffW(ext.data(), static_cast<DWORD>(ext.size()));
    const std::string look = " " + to_utf8(ext) + " ";
    for (const TypePreset &t : k_types) if ((" " + std::string(t.extensions) + " ").find(look) != std::string::npos) return t.one;
    return {};
}

Filters resolve_filters(const Query &q) {
    Filters f;
    if (!is_blank(q.type)) {
        const TypePreset *preset = nullptr;
        for (const TypePreset &t : k_types) if (same_text(q.type, t.label)) preset = &t;
        f.type = preset ? preset->filter : FDB_TYPE_FILE;
        f.extensions = preset ? preset->extensions : to_utf8(q.type);
    }
    if (!is_blank(q.size) && !same_text(q.size, k_sizes[0])) {
        f.by_size = fdb_parse_size_filter(to_utf8(q.size).c_str(), &f.min_size, &f.max_size) != FDB_FALSE;
        f.size_invalid = !f.by_size;
    }
    if (!is_blank(q.date) && !same_text(q.date, k_dates[0])) {
        f.by_date = fdb_parse_date_filter(to_utf8(q.date).c_str(), static_cast<fdb_u64>(time(nullptr)), &f.min_date, &f.max_date) != FDB_FALSE;
        f.date_invalid = !f.by_date;
    }
    return f;
}
