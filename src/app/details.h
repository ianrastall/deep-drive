// Columns such as Title, Dimensions or Length are read by add-ons, often made by
// other companies. They run in a helper process: if one crashes or hangs, that
// file's columns stay empty and nothing else is affected.
#pragma once
#include "helper.h"

// Values for `properties`, in order. Call on a background thread, one at a time.
class DetailsReader {
public:
    std::vector<std::wstring> read(const std::wstring &path, const std::vector<std::wstring> &properties, DWORD timeout_ms = 5000);
    ~DetailsReader() { helper_.stop(); }
    DWORD process_id() const { return helper_.pid; }
    static std::wstring program;               // set to use another program as the helper
private:
    bool start();
    SRWLOCK lock_ = SRWLOCK_INIT;
    HelperProcess helper_;
};

// Helper processes: if this one was started as one, run it.
bool run_details_helper(int argc, wchar_t **argv);
bool run_properties_helper(int argc, wchar_t **argv);

// Windows' Properties window, also in a helper process. False if there are too many files.
bool show_properties(const std::vector<std::wstring> &paths);
