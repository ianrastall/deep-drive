// Standing in for File Explorer: folders that other programs open, and Win+E. Only this
// user's own settings change, and everything changed is noted first, so that it can be
// put back exactly. Windows' own files and the settings for all users stay as they are.
#pragma once
#include "base.h"

class ExplorerSwitch {
public:
    // `classes` and `notes` are registry keys under HKEY_CURRENT_USER; tests use others.
    explicit ExplorerSwitch(std::wstring program, std::wstring classes = L"Software\\Classes",
                            std::wstring notes = L"Software\\Deep Drive\\Before");
    bool is_on() const;                        // folders open with this program
    bool turn_on(const std::wstring &undo_file);   // also writes a .reg file that undoes it
    bool turn_off();
    std::wstring owner() const;                // the program that was turned on, or empty
    void let_go();                             // without the notes: just no longer this program
private:
    struct Entry { std::wstring key, name, value; };
    std::vector<Entry> entries() const;
    std::wstring program_, classes_, notes_;
};
