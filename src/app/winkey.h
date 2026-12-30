// Win+E. Newer Windows 11 builds start File Explorer for it directly and no longer look at
// the setting that ExplorerSwitch makes. So that the key can still open this program, a small
// process runs in the background, started when the user signs in, and catches it. When that
// process is not there, Win+E is simply File Explorer's again.
#pragma once
#include "base.h"

// Decides about each key, apart from the hook so that it can be tested.
class WinE {
public:
    enum Answer { PASS, SWALLOW, OPEN };
    Answer key(DWORD vk, bool down, bool win, bool other_modifier) {
        if (vk != 'E') return PASS;
        if (!down) return std::exchange(held_, false) ? SWALLOW : PASS;
        // Still held down. (Without Win, its release was missed, and this is typing.)
        if (held_ && win) return SWALLOW;
        held_ = win && !other_modifier;
        return held_ ? OPEN : PASS;
    }
private:
    bool held_ = false;
};

bool win_e_is_on();
bool win_e_turn_on();
void win_e_turn_off();
std::wstring win_e_owner();                    // the program that is started for it, or empty
bool win_e_close(const std::wstring &program); // asks its background process to end; false if there is none
void win_e_check();                            // start it again should it have ended
bool run_win_e_helper(int argc, wchar_t **argv);
