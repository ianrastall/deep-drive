#pragma once
#include "base.h"

std::wstring to_wide(std::string_view utf8);
std::string  to_utf8(std::wstring_view text);
std::wstring with_commas(uint64_t n);
std::wstring size_text(uint64_t bytes);        // empty when unknown
std::wstring date_text(uint64_t filetime);     // empty when zero
std::wstring error_text(DWORD code);           // a short sentence for the user
bool         is_blank(std::wstring_view s);
bool         same_text(std::wstring_view a, std::wstring_view b);   // ignores case
