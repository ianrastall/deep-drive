// Work that may touch a disk runs here, never on the window's thread.
#pragma once
#include "base.h"

using Cancel = std::shared_ptr<std::atomic<bool>>;
inline Cancel make_cancel() { return std::make_shared<std::atomic<bool>>(false); }
inline bool cancelled(const Cancel &c) { return c && c->load(std::memory_order_relaxed); }

void run_in_background(std::function<void()> work);

// Hand an object to the window. If the window has gone, the object is freed.
template <class T>
void post_result(HWND hwnd, UINT msg, WPARAM wp, std::unique_ptr<T> result) {
    if (PostMessageW(hwnd, msg, wp, reinterpret_cast<LPARAM>(result.get()))) (void)result.release();
}
template <class T>
std::unique_ptr<T> take_result(LPARAM lp) { return std::unique_ptr<T>(reinterpret_cast<T *>(lp)); }
