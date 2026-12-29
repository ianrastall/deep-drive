// Pictures for the Extra Large view, made in the background.
#pragma once
#include "base.h"

struct ThumbResult {
    std::wstring path;
    uint64_t     modified;
    int          size;
    HBITMAP      bitmap = nullptr;
    ~ThumbResult() { if (bitmap) DeleteObject(bitmap); }
};

void thumbs_init(HWND notify, UINT msg);
// Draws the picture if it is ready, otherwise a plain icon, and asks for it.
void thumb_draw(HDC hdc, const RECT &box, const std::wstring &path, uint64_t modified, uint32_t attributes, int icon);
void thumbs_on_result(LPARAM lp);
