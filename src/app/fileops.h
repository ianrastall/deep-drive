// Copy, move, rename, delete and undo, all done by Windows' own copy engine
// (IFileOperation): the same progress window, questions and permissions as Explorer.
#pragma once
#include "base.h"

enum class OpKind { COPY, MOVE, RECYCLE, DELETE_FOREVER, RENAME, NEW_FOLDER, UNDO };

// One thing that happened to one item, so that it can be undone.
struct Change {
    enum Type { MOVED, CREATED, RECYCLED } type;
    std::wstring from, to;                     // CREATED has no `from`
};

struct FileOp {
    OpKind kind = OpKind::COPY;
    std::vector<std::wstring> sources;
    std::wstring folder;                       // where to
    std::wstring name;                         // RENAME, NEW_FOLDER
    std::vector<Change> undo;                  // UNDO
    int pane = 0;
    uint64_t id = 0;
};

struct OpResult {
    OpKind kind;
    uint64_t id = 0;
    int pane = 0;
    size_t asked = 0;
    bool stopped = false;                      // the user cancelled, or skipped something
    std::wstring message;
    std::wstring made;                         // path of the renamed or new item
    std::vector<Change> changes;
    size_t replaced = 0;                       // cannot be undone
};

// Runs on its own thread and posts `msg` with an OpResult. `near_window` places the windows.
// `quiet` answers every question with yes; for tests only.
void start_file_op(HWND near_window, HWND notify, UINT msg, FileOp op, bool quiet = false);
OpResult do_file_op(HWND owner, const FileOp &op, bool quiet);

// Keep only what an undo should touch: a new folder covers everything inside it.
std::vector<Change> outermost(std::vector<Change> changes);
