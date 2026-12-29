#include "text.h"

std::wstring to_wide(std::string_view utf8) {
    if (utf8.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string to_utf8(std::wstring_view text) {
    if (text.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring with_commas(uint64_t n) {
    std::wstring s = std::to_wstring(n);
    for (size_t i = s.size(); i > 3; i -= 3) s.insert(i - 3, 1, L',');
    return s;
}

std::wstring size_text(uint64_t bytes) {
    wchar_t buf[64];
    if (bytes == FDB_SIZE_UNKNOWN || !StrFormatByteSizeW(static_cast<LONGLONG>(bytes), buf, 64)) return {};
    return buf;
}

std::wstring date_text(uint64_t filetime) {
    if (filetime == 0) return {};
    FILETIME ft = {static_cast<DWORD>(filetime), static_cast<DWORD>(filetime >> 32)};
    SYSTEMTIME utc, local;
    wchar_t date[64] = L"", time[64] = L"";
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return {};
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date, 64, nullptr);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &local, nullptr, time, 64);
    return std::wstring(date) + L" " + time;
}

std::wstring error_text(DWORD code) {
    switch (code) {
        case ERROR_ACCESS_DENIED:     return L"Windows denied access to this folder.";
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_NAME:
        case ERROR_DIRECTORY:         return L"This folder does not exist.";
        case ERROR_NOT_READY:         return L"This drive is not ready.";
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_NETWORK_UNREACHABLE:
        case ERROR_NETNAME_DELETED:   return L"The network location cannot be reached.";
        default: break;
    }
    wchar_t buf[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, buf, 512, nullptr);
    while (n > 0 && (buf[n - 1] == L'\r' || buf[n - 1] == L'\n' || buf[n - 1] == L' ')) n--;
    return n ? std::wstring(buf, n) : L"Windows error " + std::to_wstring(code);
}

bool is_blank(std::wstring_view s) { return s.find_first_not_of(L" \t") == std::wstring_view::npos; }

bool same_text(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() &&
           CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
