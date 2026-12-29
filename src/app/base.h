// Common includes for the window. No exceptions, no RTTI, no framework.
#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlwapi.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fdb.h"

// Exclusive lock for the enclosing scope.
class Lock {
public:
    explicit Lock(SRWLOCK &l) : lock_(l) { AcquireSRWLockExclusive(&lock_); }
    ~Lock() { ReleaseSRWLockExclusive(&lock_); }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
private:
    SRWLOCK &lock_;
};

// Owns a Windows handle.
class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE h) : h_(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(Handle &&o) noexcept : h_(std::exchange(o.h_, nullptr)) {}
    Handle &operator=(Handle &&o) noexcept {
        if (this != &o) { reset(); h_ = std::exchange(o.h_, nullptr); }
        return *this;
    }
    ~Handle() { reset(); }
    void reset() { if (h_) CloseHandle(std::exchange(h_, nullptr)); }
    HANDLE get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }
private:
    HANDLE h_ = nullptr;
};
