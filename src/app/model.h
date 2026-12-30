// The language model. It runs in a program of its own, llama-server of llama.cpp, so that
// a fault in it or in a graphics driver cannot harm the window. That is started when it is
// first needed, listens on this computer only and with a password made up each time, and
// ends with this program or once it has not been needed for a while.
#pragma once
#include "base.h"
#include "jobs.h"

struct ModelFiles {
    std::wstring program, weights;             // llama-server.exe, *.gguf
    std::wstring log;                          // what the program says, written anew at each start
    bool complete() const { return !program.empty() && !weights.empty(); }
};
// In a folder, or in folders directly inside it.
ModelFiles find_model(const std::wstring &folder);

class LocalModel {
public:
    // Waits for the answer, from seconds to minutes; never on the window's thread. False
    // if cancelled, or if there is a `message` for the user. `loading` is called if the
    // program has to be started first.
    bool ask(const ModelFiles &files, const std::string &request, const Cancel &cancel,
             const std::function<void()> &loading, std::string &answer, std::wstring &message);
    // True if it does not run, or no longer.
    bool stop_if_idle(ULONGLONG ms);
    void stop();                               // waits for an answer under way, so cancel that first
private:
    bool start(const ModelFiles &files, const Cancel &cancel, std::wstring &message);
    void end();
    SRWLOCK lock_ = SRWLOCK_INIT;
    Handle process_, job_;
    std::wstring running_;                     // the weights it has loaded
    std::string password_;
    uint16_t port_ = 0;
    ULONGLONG used_ = 0;
};
