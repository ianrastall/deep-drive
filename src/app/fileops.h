// Copy, move, rename, delete and undo, all done by Windows' own copy engine
// (IFileOperation): the same progress window, questions and permissions as Explorer.
#pragma once
#include "base.h"

enum class OpKind { COPY, MOVE, RECYCLE, DELETE_FOREVER, RENAME, NEW_FOLDER, UNDO, EMPTY_BIN, ARRANGE };

// One thing that happened to one item, so that it can be undone.
struct Change {
    enum Type { MOVED, CREATED, RECYCLED } type;
    std::wstring from, to;                     // CREATED has no `from`
    // A folder made to put files into: undoing removes it only once it is empty.
    bool holder = false;
};

struct FileOp {
    OpKind kind = OpKind::COPY;
    std::vector<std::wstring> sources;         // EMPTY_BIN: drives
    uint64_t items = 0, bytes = 0;             // EMPTY_BIN: what was in it
    std::wstring folder;                       // where to
    std::wstring name;                         // RENAME, NEW_FOLDER
    std::vector<Change> undo;                  // UNDO
    // ARRANGE: files that each get a new name, or go into a folder that is made if need be.
    // Never replaces anything: a taken name gets a number, as in "name (2)".
    std::vector<Change> moves;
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
    std::vector<std::wstring> emptied;         // drives whose Recycle Bin was
    uint64_t items = 0, bytes = 0;
};

// Runs on its own thread and posts `msg` with an OpResult. `near_window` places the windows.
// `quiet` answers every question with yes; for tests only.
void start_file_op(HWND near_window, HWND notify, UINT msg, FileOp op, bool quiet = false);
OpResult do_file_op(HWND owner, const FileOp &op, bool quiet);

// Once the Recycle Bins of these drives are empty, their files cannot come back.
void forget_recycled(std::vector<std::vector<Change>> &undo, const std::vector<std::wstring> &emptied);

// How many files or folders of the user's an operation is about.
size_t item_count(const FileOp &op);
size_t item_count(const std::vector<Change> &changes);

// Keep only what an undo should touch: a new folder covers everything inside it.
std::vector<Change> outermost(std::vector<Change> changes);
