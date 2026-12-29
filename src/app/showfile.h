// "Show in folder" in browsers and other programs: Windows opens the folder, looks for it in
// Explorer's list of open windows, and asks that window to select the file. A folder that
// another program has just opened here is therefore put on that list for a short time.
// Without it the program would wait 20 seconds, and nothing would be selected.
#pragma once
#include "base.h"

// `msg` is posted with an OpenRequest once files are to be selected.
void expect_selection(HWND hwnd, UINT msg, const std::wstring &folder);
void end_expecting();                          // before the window goes
