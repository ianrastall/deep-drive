#include "model.h"
#include "helper.h"
#include "json.h"
#include "paths.h"
#include "text.h"

#include <algorithm>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <objbase.h>

// ---- Files -----------------------------------------------------------------

template <class Fn> static void each_in(const std::wstring &folder, Fn fn) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(long_path(join_path(folder, L"*")).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do if (lstrcmpW(fd.cFileName, L".") != 0 && lstrcmpW(fd.cFileName, L"..") != 0) fn(fd); while (FindNextFileW(h, &fd));
    FindClose(h);
}

ModelFiles find_model(const std::wstring &folder) {
    ModelFiles m;
    uint64_t largest = 0;
    std::vector<std::wstring> inside;
    auto look = [&](const std::wstring &in, bool deeper) {
        each_in(in, [&](const WIN32_FIND_DATAW &fd) {
            const std::wstring_view name = fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (deeper) inside.push_back(join_path(in, name));
            } else if (m.program.empty() && same_text(name, L"llama-server.exe")) {
                m.program = join_path(in, name);
            } else if (const uint64_t size = static_cast<uint64_t>(fd.nFileSizeHigh) << 32 | fd.nFileSizeLow;
                       name.size() > 5 && same_text(name.substr(name.size() - 5), L".gguf") && size > largest) {
                largest = size;                // beside it there may be small parts for pictures
                m.weights = join_path(in, name);
            }
        });
    };
    look(folder, true);
    for (const std::wstring &f : inside) look(f, false);
    return m;
}

// ---- Talking to it ---------------------------------------------------------

namespace {
struct Socket {
    SOCKET s;
    explicit Socket(SOCKET from) : s(from) {}
    ~Socket() { if (s != INVALID_SOCKET) closesocket(s); }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
};
}

static bool sockets_ready() {
    static const bool ok = [] { WSADATA d; return WSAStartup(MAKEWORD(2, 2), &d) == 0; }();
    return ok;
}

static sockaddr_in this_computer(uint16_t port) {
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

static uint16_t free_port() {
    Socket s(socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in a = this_computer(0);
    int size = sizeof(a);
    if (s.s == INVALID_SOCKET || bind(s.s, reinterpret_cast<sockaddr *>(&a), size) || getsockname(s.s, reinterpret_cast<sockaddr *>(&a), &size)) return 0;
    return ntohs(a.sin_port);
}

// Closing the connection early makes the other side stop, too.
static bool http(uint16_t port, const std::string &request, const Cancel &cancel, ULONGLONG ms, int &status, std::string &body) {
    const ULONGLONG end = GetTickCount64() + ms;
    Socket s(socket(AF_INET, SOCK_STREAM, 0));
    u_long on = 1;
    if (s.s == INVALID_SOCKET || ioctlsocket(s.s, FIONBIO, &on)) return false;
    auto wait = [&](bool to_write) {
        while (!cancelled(cancel) && GetTickCount64() < end) {
            fd_set set, failed;
            FD_ZERO(&set);
            FD_ZERO(&failed);
            FD_SET(s.s, &set);
            FD_SET(s.s, &failed);
            const timeval t = {0, 50000};
            const int n = select(0, to_write ? nullptr : &set, to_write ? &set : nullptr, &failed, &t);
            if (n < 0 || FD_ISSET(s.s, &failed)) return false;
            if (n > 0) return true;
        }
        return false;
    };
    const sockaddr_in a = this_computer(port);
    if (connect(s.s, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) && WSAGetLastError() != WSAEWOULDBLOCK) return false;
    for (size_t at = 0; at < request.size();) {
        if (!wait(true)) return false;
        const int n = send(s.s, request.data() + at, static_cast<int>(std::min<size_t>(request.size() - at, 1 << 16)), 0);
        if (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK) return false;
        if (n > 0) at += static_cast<size_t>(n);
    }
    std::string got;
    char buf[8192];
    for (;;) {
        if (!wait(false)) return false;
        const int n = recv(s.s, buf, sizeof(buf), 0);
        if (n == 0) break;
        if (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK) return false;
        if (n > 0) got.append(buf, static_cast<size_t>(n));
        if (got.size() > (16u << 20)) return false;
    }
    const size_t head = got.find("\r\n\r\n");
    if (head == std::string::npos || got.compare(0, 7, "HTTP/1.") != 0 || got.size() < 12) return false;
    status = atoi(got.c_str() + 9);
    body = got.substr(head + 4);
    return true;
}

// ---- Running it ------------------------------------------------------------

static std::string made_up_password() {
    std::string out;
    for (int i = 0; i < 2; ++i) {
        GUID g;
        if (FAILED(CoCreateGuid(&g))) return {};
        const auto *b = reinterpret_cast<const unsigned char *>(&g);
        for (size_t k = 0; k < sizeof(g); ++k) {
            out += "0123456789abcdef"[b[k] >> 4];
            out += "0123456789abcdef"[b[k] & 15];
        }
    }
    return out;
}

// This program's, but without settings meant for a llama-server of the user's own.
// The password goes here because every program can read a command line.
static std::wstring environment(const std::string &password) {
    std::wstring out;
    if (wchar_t *all = GetEnvironmentStringsW()) {
        for (const wchar_t *v = all; *v; v += wcslen(v) + 1) {
            if (_wcsnicmp(v, L"LLAMA_", 6) != 0) out.append(v, wcslen(v) + 1);
        }
        FreeEnvironmentStringsW(all);
    }
    return out + L"LLAMA_API_KEY=" + to_wide(password) + L'\0';
}

void LocalModel::end() {
    if (process_) {
        TerminateProcess(process_.get(), 1);
        WaitForSingleObject(process_.get(), 5000);
    }
    process_.reset();
    job_.reset();
    running_.clear();
}

bool LocalModel::start(const ModelFiles &files, const Cancel &cancel, std::wstring &message) {
    end();
    port_ = sockets_ready() ? free_port() : 0;
    password_ = made_up_password();
    if (!port_ || password_.empty()) {
        message = L"Windows did not allow a connection to the language model.";
        return false;
    }
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
    Handle in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr));
    Handle out(CreateFileW(files.log.empty() ? L"NUL" : files.log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           &inherit, files.log.empty() ? OPEN_EXISTING : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!out) out = Handle(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr));

    // It must not stay behind, whatever happens to this program.
    job_ = Handle(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (!in || !out || !job_ || !SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation, &limit, sizeof(limit))) {
        message = L"The language model could not be started. " + error_text(GetLastError());
        return false;
    }

    HANDLE pass[2] = {in.get(), out.get()};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<BYTE> mem(size);
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in.get();
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = out.get();
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(mem.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size)) return false;
    UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof(pass), nullptr, nullptr);

    // How much of it goes onto the graphics card, it finds out by itself.
    std::wstring cmd = quoted_arg(files.program).substr(1) + L" -m" + quoted_arg(files.weights) +
                       L" --host 127.0.0.1 --port " + std::to_wstring(port_) +
                       L" -c 8192 -np 1 --cache-ram 0 --jinja --offline --no-ui --no-slots";
    std::wstring env = environment(password_);
    PROCESS_INFORMATION pi = {};
    const BOOL ok = CreateProcessW(files.program.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | CREATE_NO_WINDOW |
                                       BELOW_NORMAL_PRIORITY_CLASS,
                                   env.data(), parent_path(files.program).c_str(), &si.StartupInfo, &pi);
    const DWORD error = GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) {
        message = L"The language model could not be started. " + error_text(error);
        return false;
    }
    process_ = Handle(pi.hProcess);
    Handle thread(pi.hThread);
    if (!AssignProcessToJobObject(job_.get(), pi.hProcess)) {
        end();
        message = L"The language model could not be started.";
        return false;
    }
    ResumeThread(pi.hThread);

    // Reading gigabytes from a hard disk takes its time.
    const ULONGLONG until = GetTickCount64() + 5 * 60 * 1000;
    while (!cancelled(cancel) && GetTickCount64() < until) {
        int status = 0;
        std::string body;
        if (WaitForSingleObject(process_.get(), 150) == WAIT_OBJECT_0) {
            message = L"The language model ended while it was starting." + (files.log.empty() ? std::wstring() : L" What it said is in " + files.log);
            end();
            return false;
        }
        if (http(port_, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", cancel, 1000, status, body) && status == 200) {
            running_ = files.weights;
            return true;
        }
    }
    end();
    if (!cancelled(cancel)) message = L"The language model took too long to start.";
    return false;
}

bool LocalModel::ask(const ModelFiles &files, const std::string &request, const Cancel &cancel,
                     const std::function<void()> &loading, std::string &answer, std::wstring &message) {
    Lock l(lock_);
    if (cancelled(cancel)) return false;
    if (!process_ || WaitForSingleObject(process_.get(), 0) == WAIT_OBJECT_0 || running_ != files.weights) {
        loading();
        if (!start(files, cancel, message)) return false;
    }
    int status = 0;
    std::string body;
    const bool ok = http(port_, "POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Type: application/json\r\n"
                                "Authorization: Bearer " + password_ + "\r\nContent-Length: " + std::to_string(request.size()) + "\r\n\r\n" + request,
                         cancel, 10 * 60 * 1000, status, body);
    used_ = GetTickCount64();
    if (cancelled(cancel)) return false;
    if (!ok) {
        end();                                 // the next question starts it again
        message = L"The language model stopped working.";
        return false;
    }
    Json j;
    const Json *found = read_json(body, j) ? &j : nullptr;
    if (found) found = found->get("choices");
    if (found) found = found->kind == Json::ARRAY && !found->items.empty() ? found->items[0].get("message") : nullptr;
    if (found) found = found->get("content");
    if (status != 200 || !found || found->kind != Json::STRING) {
        message = L"The language model did not understand the question (" + std::to_wstring(status) + L").";
        return false;
    }
    answer = found->text;
    return true;
}

bool LocalModel::stop_if_idle(ULONGLONG ms) {
    if (!TryAcquireSRWLockExclusive(&lock_)) return false;             // at work
    const bool idle = !process_ || GetTickCount64() - used_ >= ms;
    if (idle) end();
    ReleaseSRWLockExclusive(&lock_);
    return idle;
}

void LocalModel::stop() {
    Lock l(lock_);
    end();
}
