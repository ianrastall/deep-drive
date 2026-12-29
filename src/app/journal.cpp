#include "journal.h"

#include <winioctl.h>

#ifndef FSCTL_READ_UNPRIVILEGED_USN_JOURNAL
#define FSCTL_READ_UNPRIVILEGED_USN_JOURNAL CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 234, METHOD_NEITHER, FILE_ANY_ACCESS)
#endif

// What can change a name, a size, a date or an attribute
static constexpr DWORD k_reasons =
    USN_REASON_DATA_OVERWRITE | USN_REASON_DATA_EXTEND | USN_REASON_DATA_TRUNCATION | USN_REASON_FILE_CREATE |
    USN_REASON_FILE_DELETE | USN_REASON_RENAME_OLD_NAME | USN_REASON_RENAME_NEW_NAME | USN_REASON_BASIC_INFO_CHANGE |
    USN_REASON_HARD_LINK_CHANGE | USN_REASON_REPARSE_POINT_CHANGE;

Journal::Journal(const std::wstring &drive)
    : volume_(CreateFileW((L"\\\\.\\" + drive.substr(0, 2)).c_str(), FILE_TRAVERSE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr)),
      event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)), buf_(256 * 1024 / 8) {}

bool Journal::request(uint64_t id, uint64_t position, bool wait, HANDLE stop, DWORD &got) {
    READ_USN_JOURNAL_DATA rq = {};
    rq.StartUsn = static_cast<USN>(position);
    rq.ReasonMask = k_reasons;
    rq.BytesToWaitFor = wait ? 1 : 0;
    rq.UsnJournalID = id;
    OVERLAPPED ov = {};
    ov.hEvent = event_.get();
    ResetEvent(event_.get());
    got = 0;
    if (!DeviceIoControl(volume_.get(), FSCTL_READ_UNPRIVILEGED_USN_JOURNAL, &rq, sizeof(rq), buf_.data(),
                         static_cast<DWORD>(buf_.size() * 8), nullptr, &ov) && GetLastError() != ERROR_IO_PENDING) return false;
    bool stopped = false;
    if (stop) {
        HANDLE both[2] = {stop, event_.get()};
        stopped = WaitForMultipleObjects(2, both, FALSE, INFINITE) == WAIT_OBJECT_0;
        if (stopped) CancelIoEx(volume_.get(), &ov);
    }
    const bool ok = GetOverlappedResult(volume_.get(), &ov, &got, TRUE) != 0;
    return ok && !stopped && got >= sizeof(USN);
}

Journal::Result Journal::read(uint64_t id, uint64_t &position, std::vector<uint64_t> &folders) {
    DWORD got = 0;
    if (!request(id, position, false, nullptr, got)) {
        const DWORD e = GetLastError();
        return e == ERROR_JOURNAL_ENTRY_DELETED || e == ERROR_JOURNAL_NOT_ACTIVE || e == ERROR_JOURNAL_DELETE_IN_PROGRESS ||
               e == ERROR_INVALID_PARAMETER ? LOST : FAILED;
    }
    const BYTE *p = reinterpret_cast<const BYTE *>(buf_.data());
    const uint64_t next = buf_[0];
    for (DWORD at = sizeof(USN); at + offsetof(USN_RECORD, FileName) <= got;) {
        const auto *r = reinterpret_cast<const USN_RECORD *>(p + at);
        if (r->RecordLength < offsetof(USN_RECORD, FileName) || r->RecordLength > got - at) break;
        // Runs of records are about one folder.
        if (r->MajorVersion == 2 && (folders.empty() || folders.back() != r->ParentFileReferenceNumber)) {
            folders.push_back(r->ParentFileReferenceNumber);
        }
        // Only the folder itself tells its dates reliably.
        if (r->MajorVersion == 2 && (r->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) && (r->Reason & USN_REASON_BASIC_INFO_CHANGE)) {
            folders.push_back(r->FileReferenceNumber);
        }
        at += r->RecordLength;
    }
    const bool end = next == position;
    position = next;
    return end ? END : MORE;
}

bool Journal::wait(uint64_t id, uint64_t position, HANDLE stop) {
    DWORD got = 0;
    // Windows wakes this up when something changes, but often cannot pass on what. That is
    // no matter: it is read next.
    return request(id, position, true, stop, got) || (GetLastError() == ERROR_INVALID_USER_BUFFER && WaitForSingleObject(stop, 0) != WAIT_OBJECT_0);
}
