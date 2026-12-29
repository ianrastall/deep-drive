// Windows' own right-click menu, with everything other programs add to it. Those
// add-ons run in a helper process that is started ahead of time, since loading them
// takes a second. If it hangs or crashes, the window shows its plain menu instead.
#pragma once
#include "helper.h"

struct ShellMenuAsk {
    std::vector<std::wstring> paths;           // the menu of these items,
    std::wstring folder;                       // or of this folder's background
    std::wstring handled;                      // Windows commands the window does itself: "open,cut"
    HMENU after_open = nullptr;                // the window's own commands, to be mixed in.
    HMENU after_copy = nullptr;                // For a background the first ones go on top.
    bool  extended = false, dark = false;      // Shift was down
};

enum class MenuNews {
    READY,      // answer with show() or cancel()
    CLOSED,     // nothing chosen
    OWN,        // `id` is one of the window's own commands
    HANDLED,    // `verb` is one of `handled`
    RUNNING,    // the helper is carrying it out; `verb` is known for some
    FAILED
};

struct MenuEvent {
    uint64_t request = 0;
    MenuNews news = MenuNews::FAILED;
    HWND     helper = nullptr;
    DWORD    pid = 0;
    int      id = 0;
    std::wstring verb;
};

class ShellMenu {
public:
    // `msg` is posted with a MenuEvent.
    void init(HWND hwnd, UINT msg) { hwnd_ = hwnd; msg_ = msg; }
    void warm();                               // have a helper standing by
    uint64_t ask(const ShellMenuAsk &a);       // takes the menus
    static void show(const MenuEvent &ready, POINT at);
    static void cancel(const MenuEvent &ready);
    void give_up();                            // it takes too long
    void end();
private:
    struct Standby;
    std::shared_ptr<Standby> standby();
    void drop(const std::shared_ptr<Standby> &s);
    HWND hwnd_ = nullptr;
    UINT msg_ = 0;
    uint64_t last_ = 0;
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::shared_ptr<Standby> now_;
};

bool run_menu_helper(int argc, wchar_t **argv);
