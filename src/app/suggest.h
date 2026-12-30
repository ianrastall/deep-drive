// What a language model may be asked to do here, and what becomes of its answers.
//
// The model never acts. It fills in one short text for each file: a name, or a folder.
// The checks below treat that text as they would a stranger's: it cannot name another
// place, change what kind of file something is, or delete anything. What passes is only
// shown (suggestview.cpp), and done by Deep Drive's own file operations if the user
// says so. A new kind of task needs an entry in the table in suggest.cpp and a check.
#pragma once
#include "fileops.h"

enum class Task { RENAME, SORT };

struct TaskFile {
    std::wstring path;
    std::wstring kind;                         // "picture", see kind_of(); empty if unknown
    uint64_t     modified = 0;
};

struct Suggestion {
    std::wstring target;                       // the new name, or the folder. Empty: leave the file alone
    std::wstring note;                         // for the user
    bool         tick = false;                 // whether to do it unless the user says otherwise
};

constexpr size_t k_task_files_max = 300;
constexpr wchar_t k_new_folder[] = L"New folder";            // as a note

// How many files, from `first` on, to ask about at once.
size_t task_batch(Task task, const std::vector<TaskFile> &files, size_t first);

// What to send. `folders` are those that it should know of, `wish` is what the user typed.
std::string task_request(Task task, const std::vector<TaskFile> &files, size_t first, size_t count,
                         const std::vector<std::wstring> &folders, const std::wstring &wish);

// One text for each file. False if the answer is not in the agreed form.
bool read_task_answer(const std::string &content, size_t count, std::vector<std::wstring> &out);

Suggestion check_new_name(const TaskFile &file, const std::wstring &answer, const std::wstring &wish);
Suggestion check_folder(const std::wstring &answer, const std::vector<std::wstring> &folders, const std::wstring &wish = {});

// Asked to use the folders that are there, a small model puts everything into them, whether it
// fits or not. So it first sorts freely, and is then asked which of its folders are already
// there under another name. An answer is one of `existing`, or empty.
std::string match_request(const std::vector<std::wstring> &proposed, const std::vector<std::wstring> &existing);
bool read_match_answer(const std::string &content, const std::vector<std::wstring> &proposed,
                       const std::vector<std::wstring> &existing, std::vector<std::wstring> &out);

// Why Windows would not take this name, or nobody would want it. Empty if it is fine.
std::wstring name_problem(std::wstring_view name);

// Where the file would be then. `base` is the folder that is being sorted.
std::wstring task_target(Task task, const TaskFile &file, const std::wstring &target, const std::wstring &base);

// Hidden files, and those of Windows and of programs, are left alone.
bool may_arrange(const std::wstring &path, uint32_t attributes);
