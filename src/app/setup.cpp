#include "setup.h"
#include "helper.h"
#include "paths.h"
#include "text.h"
#include "winkey.h"

#include <algorithm>
#include <shlobj.h>
#include <tlhelp32.h>

static bool there(const std::wstring &path) { return GetFileAttributesW(long_path(path).c_str()) != INVALID_FILE_ATTRIBUTES; }

// ---- Places ----------------------------------------------------------------

DataPlace data_place(const std::wstring &program, const std::wstring &local_app_data) {
    const std::wstring beside = parent_path(program);
    if (local_app_data.empty() || there(join_path(beside, L"file-db.ini")) || there(join_path(beside, L"portable.txt"))) return {beside, true};
    return {join_path(local_app_data, L"Deep Drive"), false};
}

DataPlace data_place() {
    std::wstring local(32768, L'\0');
    local.resize(GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), static_cast<DWORD>(local.size())));
    if (root_length(local) == 0) {
        PWSTR p = nullptr;
        local = SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p)) && p ? p : L"";
        CoTaskMemFree(p);
    }
    return data_place(this_program(), local);
}

ExplorerSwitch explorer_switch() {
#ifdef FDB_TEST_HOOKS
    wchar_t base[256];
    const DWORD n = GetEnvironmentVariableW(L"FDB_TEST_REG", base, 256);
    if (n > 0 && n < 256) return ExplorerSwitch(this_program(), std::wstring(base) + L"\\Classes", std::wstring(base) + L"\\Notes\\Before");
#endif
    return ExplorerSwitch(this_program());
}

std::wstring undo_file() { return join_path(data_place().folder, L"Back to File Explorer.reg"); }

// ---- Closing ---------------------------------------------------------------

static bool others_run(const std::wstring &program) {
    Handle all(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W e = {};
    e.dwSize = sizeof(e);
    const std::wstring name = leaf_name(program);
    for (BOOL more = all && Process32FirstW(all.get(), &e); more; more = Process32NextW(all.get(), &e)) {
        if (e.th32ProcessID != GetCurrentProcessId() && same_text(e.szExeFile, name) && same_text(program_of(e.th32ProcessID), program)) return true;
    }
    return false;
}

bool close_copies(const std::wstring &program, DWORD wait_ms) {
    struct Find { const std::wstring &program; std::vector<HWND> asked; } f = {program, {}};
    const ULONGLONG end = GetTickCount64() + wait_ms;
    // The background process goes by its name: an update may have moved its file elsewhere since it started.
    while (win_e_close(program) || others_run(program)) {
        // More than one window may be open, and each is asked once.
        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
            auto *to = reinterpret_cast<Find *>(lp);
            wchar_t cls[32] = L"";
            DWORD pid = 0;
            if (!GetClassNameW(h, cls, 32) || lstrcmpW(cls, L"FileDBMainWindow") != 0 || !IsWindowEnabled(h)) return TRUE;     // it is asking something
            GetWindowThreadProcessId(h, &pid);
            if (std::find(to->asked.begin(), to->asked.end(), h) != to->asked.end() || !same_text(program_of(pid), to->program)) return TRUE;
            to->asked.push_back(h);
            PostMessageW(h, WM_CLOSE, 0, 0);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&f));
        if (GetTickCount64() >= end) return false;
        Sleep(100);
    }
    return true;
}

// ---- From an older copy ----------------------------------------------------

bool find_older_copy(OlderCopy &old) {
    const std::wstring folders = explorer_switch().owner(), win_e = win_e_owner();
    for (const std::wstring &p : {folders, win_e}) {
        if (p.empty() || same_text(p, this_program()) || !there(p) || !there(join_path(parent_path(p), L"file-db.ini"))) continue;
        old = {p, same_text(p, folders), same_text(p, win_e)};
        return true;
    }
    return false;
}

static void forget_index(const std::wstring &folder) {
    for (const wchar_t *pattern : {L"*.fdb", L"*.changes", L"*.fdb.old", L"*.building", L"*.merged", L"*.changes.tmp"}) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(long_path(join_path(folder, pattern)).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do DeleteFileW(long_path(join_path(folder, fd.cFileName)).c_str()); while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(long_path(folder).c_str());               // unless something else is in it
}

bool copy_belongings(const std::wstring &from, const std::wstring &to, HWND owner, std::wstring &trouble) {
    CreateDirectoryW(long_path(to).c_str(), nullptr);
    const std::wstring ini = join_path(to, L"file-db.ini");
    if (!CopyFileW(long_path(join_path(from, L"file-db.ini")).c_str(), long_path(ini).c_str(), TRUE)) {
        trouble = L"The settings could not be copied. " + error_text(GetLastError());
        return false;
    }
    // The language model is large, and stays where it is.
    wchar_t model[8] = L"";
    GetPrivateProfileStringW(L"model", L"folder", L"", model, 8, ini.c_str());
    if (!model[0] && there(join_path(from, L"model"))) WritePrivateProfileStringW(L"model", L"folder", join_path(from, L"model").c_str(), ini.c_str());

    const std::wstring index = join_path(from, L"index"), into = join_path(to, L"index");
    std::wstring list;
    for (const wchar_t *pattern : {L"*.fdb", L"*.changes"}) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(long_path(join_path(index, pattern)).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do list += join_path(index, fd.cFileName) + L'\0'; while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (list.empty()) return true;
    list += L'\0';
    const std::wstring target = into + L'\0';
    CreateDirectoryW(long_path(into).c_str(), nullptr);
    // Shows how far it is, should it take long.
    SHFILEOPSTRUCTW op = {};
    op.hwnd = owner;
    op.wFunc = FO_COPY;
    op.pFrom = list.c_str();
    op.pTo = target.c_str();
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI;
#ifdef FDB_TEST_HOOKS
    if (GetEnvironmentVariableW(L"FDB_TEST_QUIET", nullptr, 0)) op.fFlags |= FOF_SILENT;
#endif
    if (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted) return true;
    forget_index(into);                        // half of one would only be in the way
    trouble = L"The search index was not copied. Everything else is here; index your drives again to search them.";
    return true;
}

bool first_start(const DataPlace &place) {
    OlderCopy old;
    if (place.portable || there(join_path(place.folder, L"file-db.ini")) || !find_older_copy(old)) return true;
    const std::wstring from = parent_path(old.program), what = old.folders && old.win_e ? L"Folders and Win+E" : old.folders ? L"Folders" : L"Win+E";
    const int answer = MessageBoxW(nullptr, (L"Use this Deep Drive from now on, instead of the one in " + from + L"?\n\n"
        L"Your settings and search index are copied from there. " + what + L" will open this one.\n\n"
        L"The old folder stays as it is.").c_str(), L"Deep Drive", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND);
    if (answer != IDYES) return true;
    if (!close_copies(old.program, 20000)) {
        MessageBoxW(nullptr, L"The other Deep Drive is still busy. Please wait until it has finished, or close it, and then start this one again.\n\nNothing was changed.",
                    L"Deep Drive", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        return false;
    }
    std::wstring trouble;
    if (copy_belongings(from, place.folder, nullptr, trouble)) {
        if (old.folders && !explorer_switch().turn_on(undo_file())) trouble += (trouble.empty() ? L"" : L"\n\n") + std::wstring(L"Windows did not accept the change for folders. See Tools > Use Deep Drive Instead of File Explorer.");
        if (old.win_e && !win_e_turn_on()) trouble += (trouble.empty() ? L"" : L"\n\n") + std::wstring(L"Windows did not accept the change for Win+E. See Tools > Open Deep Drive with Win+E.");
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    if (!trouble.empty()) MessageBoxW(nullptr, trouble.c_str(), L"Deep Drive", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
    return true;
}

// ---- For the installer -----------------------------------------------------

// Folders must never be left to a program that is no longer there.
static bool take_leave() {
    if (!close_copies(this_program(), 20000)) return false;
    ExplorerSwitch sw = explorer_switch();
    const bool ours = sw.is_on() || same_text(sw.owner(), this_program());
    if (ours && !sw.turn_off()) sw.let_go();
    win_e_turn_off();
    if (sw.is_on()) return false;
    if (ours) {
        DeleteFileW(long_path(undo_file()).c_str());
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    // The settings stay, for the next time. The index can be made again, and lists every file name.
    if (const DataPlace d = data_place(); !d.portable) {
        forget_index(join_path(d.folder, L"index"));
        DeleteFileW(long_path(join_path(d.folder, L"model.log")).c_str());
    }
    return true;
}

bool run_setup_command(int argc, wchar_t **argv, int &exit_code) {
    if (argc != 2) return false;
    const std::wstring_view what = argv[1];
    if (what == L"--setup-close") exit_code = close_copies(this_program(), 20000) ? 0 : 1;
    else if (what == L"--setup-done") win_e_check(), exit_code = 0;
    else if (what == L"--setup-remove") exit_code = take_leave() ? 0 : 1;
    else return false;
    return true;
}
