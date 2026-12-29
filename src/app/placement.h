// Where the window goes when it opens again.
#pragma once
#include "base.h"

// Windows gives the restored position of a window relative to the work area, which starts
// below a taskbar at the top and right of one at the left. Everything else is relative to the screen.
inline RECT placement_on_screen(RECT r, const RECT &monitor, const RECT &work) {
    OffsetRect(&r, work.left - monitor.left, work.top - monitor.top);
    return r;
}

// The title bar has to be in reach, whatever was saved and wherever the taskbar is now.
// `grip` is how much of the width must show.
inline RECT keep_in_reach(RECT r, const RECT &work, int grip) {
    if (r.bottom - r.top > work.bottom - work.top) r.bottom = r.top + (work.bottom - work.top);
    int dx = 0, dy = 0;
    if (r.right < work.left + grip) dx = work.left + grip - r.right;
    if (r.left > work.right - grip) dx = work.right - grip - r.left;
    if (r.top > work.bottom - grip) dy = work.bottom - grip - r.top;
    if (r.top < work.top) dy = work.top - r.top;
    OffsetRect(&r, dx, dy);
    return r;
}
