#include "thumbs.h"
#include "jobs.h"
#include "paths.h"

#include <algorithm>
#include <commoncontrols.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <unordered_map>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
struct Wanted { std::wstring path; uint64_t modified; uint32_t attributes; int size; };
struct Thumb { HBITMAP bitmap; int w, h, size; uint64_t modified, used; };
}

static HWND g_notify;
static UINT g_msg;

// Shared with the background threads
static SRWLOCK g_lock = SRWLOCK_INIT;
static std::vector<Wanted> &g_queue = *new std::vector<Wanted>;
static int g_workers;

// The window's thread only
static std::unordered_map<std::wstring, Thumb> &g_ready = *new std::unordered_map<std::wstring, Thumb>;
static uint64_t g_clock, g_bytes;
static ComPtr<IImageList> &g_jumbo = *new ComPtr<IImageList>;

static const size_t   k_queue_max = 80;
static const uint64_t k_bytes_max = 96ull << 20;

void thumbs_init(HWND notify, UINT msg) {
    g_notify = notify;
    g_msg = msg;
    SHGetImageList(SHIL_JUMBO, IID_PPV_ARGS(g_jumbo.GetAddressOf()));
}

// AlphaBlend needs colours already multiplied by alpha. Icons come without that,
// and some handlers leave the alpha channel empty, which would draw as nothing.
static void fix_alpha(HBITMAP b) {
    DIBSECTION d;
    if (GetObjectW(b, sizeof(d), &d) != sizeof(d) || d.dsBm.bmBitsPixel != 32 || !d.dsBm.bmBits) return;
    auto *px = static_cast<uint32_t *>(d.dsBm.bmBits);
    const size_t n = static_cast<size_t>(d.dsBm.bmWidth) * static_cast<size_t>(d.dsBm.bmHeight);
    if (std::none_of(px, px + n, [](uint32_t c) { return (c >> 24) != 0; })) {
        for (size_t i = 0; i < n; ++i) px[i] |= 0xFF000000u;
        return;
    }
    const bool straight = std::any_of(px, px + n, [](uint32_t c) {
        const uint32_t a = c >> 24;
        return (c & 0xFF) > a || (c >> 8 & 0xFF) > a || (c >> 16 & 0xFF) > a;
    });
    for (size_t i = 0; straight && i < n; ++i) {
        const uint32_t c = px[i], a = c >> 24;
        px[i] = a << 24 | ((c >> 16 & 0xFF) * a / 255) << 16 | ((c >> 8 & 0xFF) * a / 255) << 8 | (c & 0xFF) * a / 255;
    }
}

static void work() {
    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        Wanted w;
        {
            Lock l(g_lock);
            if (g_queue.empty()) { g_workers--; break; }
            w = std::move(g_queue.back());         // the newest is what is on screen
            g_queue.pop_back();
        }
        auto r = std::make_unique<ThumbResult>();
        r->path = w.path;
        r->modified = w.modified;
        r->size = w.size;
        ComPtr<IShellItemImageFactory> f;
        // Do not download a cloud file just to draw it.
        const bool away = (w.attributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0;
        if (SUCCEEDED(SHCreateItemFromParsingName(w.path.c_str(), nullptr, IID_PPV_ARGS(f.GetAddressOf())))) {
            f->GetImage({w.size, w.size}, away ? SIIGBF_ICONONLY : SIIGBF_RESIZETOFIT, &r->bitmap);
        }
        if (r->bitmap) fix_alpha(r->bitmap);
        post_result(g_notify, g_msg, 0, std::move(r));
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

static void want(Wanted w) {
    bool start = false;
    {
        Lock l(g_lock);
        for (const Wanted &q : g_queue) if (q.path == w.path) return;
        if (g_queue.size() >= k_queue_max) g_queue.erase(g_queue.begin());
        g_queue.push_back(std::move(w));
        if (g_workers < 4) { g_workers++; start = true; }
    }
    if (start) run_in_background(work);
}

static void forget(std::unordered_map<std::wstring, Thumb>::iterator it) {
    g_bytes -= static_cast<uint64_t>(it->second.w) * static_cast<uint64_t>(it->second.h) * 4;
    if (it->second.bitmap) DeleteObject(it->second.bitmap);
    g_ready.erase(it);
}

void thumbs_on_result(LPARAM lp) {
    auto r = take_result<ThumbResult>(lp);
    auto old = g_ready.find(r->path);
    if (old != g_ready.end()) forget(old);
    BITMAP b = {};
    if (r->bitmap) GetObjectW(r->bitmap, sizeof(b), &b);
    // Remembered even if there is no picture, so it is not asked for again.
    g_ready[r->path] = {std::exchange(r->bitmap, nullptr), b.bmWidth, b.bmHeight, r->size, r->modified, ++g_clock};
    g_bytes += static_cast<uint64_t>(b.bmWidth) * static_cast<uint64_t>(b.bmHeight) * 4;
    while ((g_bytes > k_bytes_max || g_ready.size() > 5000) && g_ready.size() > 1) {
        forget(std::min_element(g_ready.begin(), g_ready.end(), [](auto &x, auto &y) { return x.second.used < y.second.used; }));
    }
}

void thumb_draw(HDC hdc, const RECT &box, const std::wstring &path, uint64_t modified, uint32_t attributes, int icon) {
    const int bw = box.right - box.left, bh = box.bottom - box.top, size = std::min(bw, bh);
    auto it = g_ready.find(path);
    if (it == g_ready.end() || it->second.modified != modified || it->second.size != size) want({path, modified, attributes, size});
    if (it != g_ready.end() && it->second.bitmap) {
        Thumb &t = it->second;
        t.used = ++g_clock;
        double k = std::min({1.0, static_cast<double>(bw) / t.w, static_cast<double>(bh) / t.h});
        int w = static_cast<int>(t.w * k), h = static_cast<int>(t.h * k);
        HDC mem = CreateCompatibleDC(hdc);
        HGDIOBJ old = SelectObject(mem, t.bitmap);
        BLENDFUNCTION f = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        AlphaBlend(hdc, box.left + (bw - w) / 2, box.top + (bh - h) / 2, w, h, mem, 0, 0, t.w, t.h, f);
        SelectObject(mem, old);
        DeleteDC(mem);
        return;
    }
    HICON ico = nullptr;
    if (g_jumbo && SUCCEEDED(g_jumbo->GetIcon(icon, ILD_TRANSPARENT, &ico)) && ico) {
        const int s = std::min(size, 256);
        DrawIconEx(hdc, box.left + (bw - s) / 2, box.top + (bh - s) / 2, ico, s, s, 0, nullptr, DI_NORMAL);
        DestroyIcon(ico);
    }
}
