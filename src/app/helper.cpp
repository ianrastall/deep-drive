#include "helper.h"

std::wstring quoted_arg(const std::wstring &arg) {
    std::wstring out = L" \"";
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'"') out.append(slashes + 1, L'\\');
        slashes = c == L'\\' ? slashes + 1 : 0;
        out += c;
    }
    out.append(slashes, L'\\');
    return out + L"\"";
}

std::wstring program_of(DWORD pid) {
    Handle p(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    std::wstring s(32768, L'\0');
    DWORD n = static_cast<DWORD>(s.size());
    if (!p || !QueryFullProcessImageNameW(p.get(), 0, s.data(), &n)) return {};
    s.resize(n);
    return s;
}

std::wstring this_program() {
    std::wstring exe(32768, L'\0');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    return exe;
}

static void limit_job(HANDLE job, DWORD flags) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {};
    limit.BasicLimitInformation.LimitFlags = flags;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
}

bool HelperProcess::start(const std::wstring &program, const wchar_t *arg, DWORD priority) {
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
    HANDLE r1, w1, r2, w2;
    if (!CreatePipe(&r1, &w1, &inherit, 0)) return false;
    Handle child_in(r1), my_to(w1);
    if (!CreatePipe(&r2, &w2, &inherit, 0)) return false;
    Handle my_from(r2), child_out(w2);
    SetHandleInformation(my_to.get(), HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(my_from.get(), HANDLE_FLAG_INHERIT, 0);

    // Programs that an add-on starts are not the helper's, and stay when it goes.
    Handle my_job(CreateJobObjectW(nullptr, nullptr));
    limit_job(my_job.get(), JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION |
                            JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK);

    // Give it these two handles and no others.
    HANDLE pass[2] = {child_in.get(), child_out.get()};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<BYTE> mem(size);
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = child_in.get();
    si.StartupInfo.hStdOutput = child_out.get();
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(mem.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size)) return false;
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof(pass), nullptr, nullptr);

    std::wstring cmd = quoted_arg(program).substr(1) + L" " + arg;
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(program.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | CREATE_NO_WINDOW | priority,
                             nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) return false;
    AssignProcessToJobObject(my_job.get(), pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    process = Handle(pi.hProcess);
    pid = pi.dwProcessId;
    job = std::move(my_job);
    to = std::move(my_to);
    from = std::move(my_from);
    got_.clear();
    return true;
}

void HelperProcess::stop() {
    if (process) TerminateProcess(process.get(), 1);
    process.reset();
    job.reset();
    to.reset();
    from.reset();
    pid = 0;
}

void HelperProcess::let_go() { limit_job(job.get(), JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK); }

bool HelperProcess::write(std::wstring_view text) {
    while (!text.empty()) {
        const std::wstring_view part = text.substr(0, 1u << 20);
        DWORD n = 0;
        if (!WriteFile(to.get(), part.data(), static_cast<DWORD>(part.size() * sizeof(wchar_t)), &n, nullptr)) return false;
        text.remove_prefix(part.size());
    }
    return true;
}

bool HelperProcess::read_line(std::wstring &line) {
    size_t end;
    while ((end = got_.find(L'\n')) == std::wstring::npos) {
        wchar_t buf[512];
        DWORD n = 0;
        if (!ReadFile(from.get(), buf, sizeof(buf), &n, nullptr) || n == 0) return false;
        got_.append(buf, n / sizeof(wchar_t));
        if (got_.size() > (32u << 20)) return false;       // no answer is that long
    }
    line = got_.substr(0, end);
    got_.erase(0, end + 1);
    return true;
}
