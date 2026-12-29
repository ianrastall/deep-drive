#include "paths.h"
#include "text.h"

static bool is_letter(wchar_t c) { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); }

size_t root_length(std::wstring_view p) {
    if (p.size() >= 3 && is_letter(p[0]) && p[1] == L':' && p[2] == L'\\') return 3;
    if (p.size() < 5 || p[0] != L'\\' || p[1] != L'\\' || p[2] == L'\\' || p[2] == L'?' || p[2] == L'.') return 0;
    size_t share = p.find(L'\\', 2);
    if (share == std::wstring_view::npos || share + 1 >= p.size() || p[share + 1] == L'\\') return 0;
    size_t end = p.find(L'\\', share + 1);
    return end == std::wstring_view::npos ? p.size() : end;
}

std::wstring long_path(const std::wstring &path) {
    if (path.compare(0, 4, L"\\\\?\\") == 0) return path;
    if (path.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC" + path.substr(1);
    return L"\\\\?\\" + path;
}

std::wstring parent_path(const std::wstring &path) {
    size_t root = root_length(path);
    if (root == 0 || path.size() <= root) return {};
    size_t slash = path.rfind(L'\\');
    return path.substr(0, slash < root ? root : slash);
}

std::wstring join_path(const std::wstring &folder, std::wstring_view name) {
    std::wstring out;
    out.reserve(folder.size() + 1 + name.size());
    out = folder;
    if (!out.empty() && out.back() != L'\\') out += L'\\';
    out += name;
    return out;
}

std::wstring leaf_name(const std::wstring &path) {
    if (path.size() <= root_length(path)) return path;
    return path.substr(path.rfind(L'\\') + 1);
}

bool clean_typed_path(std::wstring_view typed, std::wstring &out) {
    size_t a = typed.find_first_not_of(L" \t\""), b = typed.find_last_not_of(L" \t\"");
    std::wstring s(a == std::wstring_view::npos ? std::wstring_view() : typed.substr(a, b - a + 1));
    if (s.empty() || same_text(s, L"This PC")) {
        out.clear();
        return true;
    }
    if (s.find(L'%') != std::wstring::npos) {
        std::wstring e(32768, L'\0');
        DWORD n = ExpandEnvironmentStringsW(s.c_str(), e.data(), static_cast<DWORD>(e.size()));
        if (n > 0 && n <= e.size()) s.assign(e, 0, n - 1);
    }
    for (wchar_t &c : s) if (c == L'/') c = L'\\';
    if (s.compare(0, 8, L"\\\\?\\UNC\\") == 0) s = L"\\\\" + s.substr(8);
    else if (s.compare(0, 4, L"\\\\?\\") == 0) s = s.substr(4);
    if (s.size() == 2 && s[1] == L':') s += L'\\';
    if (root_length(s) == 0) return false;

    // Resolves ".." and doubled backslashes; does not touch the disk.
    std::wstring full(32768, L'\0');
    DWORD n = GetFullPathNameW(s.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (n == 0 || n >= full.size()) return false;
    full.resize(n);
    size_t root = root_length(full);
    if (root == 0) return false;
    while (full.size() > root && full.back() == L'\\') full.pop_back();
    full[0] = static_cast<wchar_t>(full[0] >= L'a' && full[0] <= L'z' ? full[0] - 32 : full[0]);
    out = std::move(full);
    return true;
}

std::wstring true_case(const std::wstring &path) {
    size_t at = root_length(path);
    if (at == 0) return path;
    std::wstring out = path.substr(0, at);
    while (at < path.size()) {
        if (path[at] == L'\\') at++;
        size_t end = path.find(L'\\', at);
        if (end == std::wstring::npos) end = path.size();
        std::wstring next = join_path(out, std::wstring_view(path).substr(at, end - at));
        WIN32_FIND_DATAW fd;
        // A wildcard here would list the folder and return some other name.
        HANDLE h = next.find_first_of(L"*?", root_length(next)) == std::wstring::npos
            ? FindFirstFileExW(long_path(next).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0)
            : INVALID_HANDLE_VALUE;
        if (h != INVALID_HANDLE_VALUE) {
            FindClose(h);
            next = join_path(out, fd.cFileName);
        }
        out = std::move(next);
        at = end;
    }
    return out;
}
