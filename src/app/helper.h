// A copy of this program that runs other companies' add-ons, so that one that crashes
// or hangs takes only the helper with it. The two talk through a pair of pipes.
#pragma once
#include "base.h"

struct HelperProcess {
    Handle process, job, to, from;
    DWORD  pid = 0;

    // The helper ends with this program, however that ends.
    bool start(const std::wstring &program, const wchar_t *arg, DWORD priority);
    void stop();                               // at once
    void let_go();                             // it may now outlive this program

    bool write(std::wstring_view text);
    bool read_line(std::wstring &line);        // waits; false if the helper has gone
private:
    std::wstring got_;
};

std::wstring this_program();
std::wstring program_of(DWORD pid);            // empty if it cannot be told
std::wstring quoted_arg(const std::wstring &arg);      // with a space before it
