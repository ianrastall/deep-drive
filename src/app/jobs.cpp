#include "jobs.h"

using Work = std::function<void()>;

static void CALLBACK on_pool_thread(PTP_CALLBACK_INSTANCE inst, void *ctx) {
    // A dead network drive can hold a thread for a minute; let the pool add others.
    CallbackMayRunLong(inst);
    std::unique_ptr<Work> work(static_cast<Work *>(ctx));
    (*work)();
}

static DWORD WINAPI on_own_thread(void *ctx) {
    std::unique_ptr<Work> work(static_cast<Work *>(ctx));
    (*work)();
    return 0;
}

void run_in_background(std::function<void()> work) {
    auto *w = new Work(std::move(work));
    if (TrySubmitThreadpoolCallback(on_pool_thread, w, nullptr)) return;
    Handle t(CreateThread(nullptr, 0, on_own_thread, w, 0, nullptr));
    if (!t) on_own_thread(w);
}
