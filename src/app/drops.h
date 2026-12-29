// What a drag carries, and what dropping it somewhere means. Needs no window.
#pragma once
#include "base.h"
#include <objidl.h>
#include <oleidl.h>

// Files as other programs expect them, on the clipboard or in a drag. Free with GlobalFree.
HGLOBAL make_hdrop(const std::vector<std::wstring> &paths);
std::vector<std::wstring> read_hdrop(HGLOBAL drop);

HRESULT make_file_data(const std::vector<std::wstring> &paths, IDataObject **out);
bool has_files(IDataObject *data);
std::vector<std::wstring> files_in(IDataObject *data);
void set_dword(IDataObject *data, const wchar_t *format, DWORD value);

// DROPEFFECT_COPY, _MOVE or _NONE. As in Explorer: Ctrl copies, Shift moves, and otherwise
// it moves within a drive and copies between drives. `keys` are MK_ flags; `allowed` is
// what the program the files come from permits.
DWORD drop_effect(const std::vector<std::wstring> &files, const std::wstring &folder, DWORD keys, DWORD allowed);
