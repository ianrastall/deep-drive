#include "app.h"
#include <unordered_map>

// Icons by extension. SHGFI_USEFILEATTRIBUTES keeps Windows from touching the disk.
static int g_folder, g_drive;
static std::unordered_map<std::wstring, int> g_by_ext;

static int ask(const wchar_t *name, DWORD attributes, HIMAGELIST *list = nullptr) {
    SHFILEINFOW info = {};
    auto h = SHGetFileInfoW(name, attributes, &info, sizeof(info),
                            SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    if (list) *list = reinterpret_cast<HIMAGELIST>(h);
    return info.iIcon;
}

HIMAGELIST icons_init() {
    HIMAGELIST list = nullptr;
    g_folder = ask(L"folder", FILE_ATTRIBUTE_DIRECTORY, &list);
    g_drive = ask(L"C:\\", FILE_ATTRIBUTE_DIRECTORY);
    return list;
}

int icon_for(std::wstring_view name, uint32_t attributes, bool drive) {
    if (drive) return g_drive;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) return g_folder;
    size_t dot = name.rfind(L'.');
    std::wstring ext(dot == std::wstring_view::npos || name.size() - dot > 15 ? L"" : name.substr(dot));
    if (!ext.empty()) CharLowerBuffW(ext.data(), static_cast<DWORD>(ext.size()));
    auto it = g_by_ext.find(ext);
    if (it != g_by_ext.end()) return it->second;
    int icon = ask((L"x" + ext).c_str(), FILE_ATTRIBUTE_NORMAL);
    if (g_by_ext.size() < 4096) g_by_ext.emplace(std::move(ext), icon);
    return icon;
}

std::wstring type_of(const RowView &v) {
    return v.type_text ? std::wstring(v.type_text) : v.folder ? std::wstring(L"File folder") : type_name(v.name);
}
