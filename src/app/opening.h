// Folders named on the command line. The window that is already open shows them.
#pragma once
#include "base.h"

struct OpenRequest {
    std::wstring path;                         // a file or folder, or empty
    bool select = false;                       // show it in the folder it is in
    std::vector<std::wstring> also;            // names to select with it
    bool new_window = false;
    std::wstring for_explorer;                 // not a real folder: Explorer has to open it
};

// Understands what Explorer does: a path, /select,path and so on.
OpenRequest read_open_args(int argc, wchar_t *const *argv);

// Lets the window of this program that is open deal with it. False if there is none that answers.
// Until `release_turn`, other copies that are starting wait, so that they do not all open windows.
bool hand_over(const OpenRequest &r);
void release_turn();

bool read_handed_over(const COPYDATASTRUCT *cd, OpenRequest &r);
