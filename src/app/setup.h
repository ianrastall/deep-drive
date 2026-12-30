// Where this copy keeps its files, and what has to happen when it is installed, takes over
// from an older copy, or is removed.
#pragma once
#include "base.h"
#include "explorer.h"

// A copy with file-db.ini or portable.txt beside it is portable: everything stays in its
// folder. Any other keeps its settings and index in the user's own folder, so that they
// survive an update, and the program's folder can be removed.
struct DataPlace { std::wstring folder; bool portable; };
DataPlace data_place(const std::wstring &program, const std::wstring &local_app_data);
DataPlace data_place();

ExplorerSwitch explorer_switch();              // of this program
std::wstring   undo_file();                    // opens folders with File Explorer again, without this program

// Asks the windows and the background process of a copy to end, and waits. False if
// something is still busy: a copy of files that is under way is not cut short.
bool close_copies(const std::wstring &program, DWORD wait_ms);

// An older copy that opens folders or answers Win+E
struct OlderCopy {
    std::wstring program;
    bool folders = false, win_e = false;
};
bool find_older_copy(OlderCopy &old);
// Brings its settings and index along. What did not work is said in `trouble`.
bool copy_belongings(const std::wstring &from, const std::wstring &to, HWND owner, std::wstring &trouble);
// The first start of an installed copy. False: end again, nothing was changed.
bool first_start(const DataPlace &place);

// What the installer asks for. False if this is not one of its commands.
bool run_setup_command(int argc, wchar_t **argv, int &exit_code);
