// Folder paths as the window uses them: "D:\", "D:\Music", "\\server\share\x".
// No trailing backslash except on a drive root. Empty means This PC.
#pragma once
#include "base.h"

size_t       root_length(std::wstring_view path);              // 0 if not a full path
std::wstring long_path(const std::wstring &path);              // with \\?\, so length is no limit
std::wstring parent_path(const std::wstring &path);            // empty above a root
std::wstring join_path(const std::wstring &folder, std::wstring_view name);
std::wstring leaf_name(const std::wstring &path);

// Tidy what a person typed or pasted. Returns false if it is not a full path.
bool         clean_typed_path(std::wstring_view typed, std::wstring &out);

// Spell each part as it is on disk. Reads the disk.
std::wstring true_case(const std::wstring &path);
