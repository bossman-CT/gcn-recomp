// See present.h.
#include "present.h"
#include "latency.h"
#include "runtime.h"
#include "settings.h"
#include "gx/gl.h"
#include "gx/render.h"
#include "gx/render_gl.h"

#include <SDL.h>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

#if defined(_WIN32) && !defined(GCN_GL_ES)
#define GCN_PRESENT_DXGI
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <SDL_syswm.h>
#endif

namespace present {
namespace {

enum Mode { Driver, Wait, Direct };
auto& s_mode = settings::choice("graphics.frame_queue", "Developer/Tools", "Frame queue",
                                {"Driver", "Wait", "Direct"}, Driver)
                   .help("How frames reach the display when they come as fast as it refreshes. Driver is the "
                         "normal way. The others are tests of a shorter wait: Wait holds the game until the "
                         "frame before is through, and Direct (Windows, NVIDIA's GL interop) replaces a "
                         "frame that still waits with the newer one.")
                   .flags(settings::Developer);

int g_mode = Driver;

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ---- Wait: the guest, held at its frame's end ----
constexpr auto kHoldMax = std::chrono::milliseconds(25);  // never longer, whatever the display does
std::mutex g_done_mutex;
std::condition_variable g_done_cv;
uint32_t g_done_frame;

// Guest thread, at the end of frame `frame`: until the one before it is through.
void hold_guest(uint32_t frame) {
    if (clock_scale() <= 0) return;
    std::unique_lock<std::mutex> lk(g_done_mutex);
    g_done_cv.wait_for(lk, kHoldMax, [&] { return (int32_t)(g_done_frame + 1 - frame) >= 0; });
}

// ---- GCN_LATENCYLOG: when the GPU got past each swap ----
#ifndef GCN_GL_ES
struct Stamp { GLuint q; uint32_t frame; };
std::deque<Stamp> g_stamps;
std::deque<GLuint> g_free_queries;

void stamp_swap(uint32_t frame) {
    if (!latency::on()) return;
    // The GPU's clock against the host's, once a second.
    static int64_t offset, synced;
    const int64_t t = now_ns();
    if (t - synced > 1000000000) {
        GLint64 gpu = 0;
        glGetInteger64v(GL_TIMESTAMP, &gpu);
        offset = now_ns() - (int64_t)gpu;
        synced = t;
    }
    while (!g_stamps.empty()) {
        GLint ready = 0;
        glGetQueryObjectiv(g_stamps.front().q, GL_QUERY_RESULT_AVAILABLE, &ready);
        if (!ready) break;
        GLuint64 ns = 0;
        glGetQueryObjectui64v(g_stamps.front().q, GL_QUERY_RESULT, &ns);
        latency::gpu_past(g_stamps.front().frame, (int64_t)ns + offset);
        g_free_queries.push_back(g_stamps.front().q);
        g_stamps.pop_front();
    }
    if (g_stamps.size() >= 32) return;
    GLuint q = 0;
    if (g_free_queries.empty()) glGenQueries(1, &q);
    else q = g_free_queries.front(), g_free_queries.pop_front();
    glQueryCounter(q, GL_TIMESTAMP);
    glFlush();  // or it waits in the driver until the next frame
    g_stamps.push_back({q, frame});
}
#else
void stamp_swap(uint32_t) {}
#endif

// ---- Direct: a DXGI flip-model swap chain ----
#ifdef GCN_PRESENT_DXGI
template <typename T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

struct Dxgi {
    // The swap chain has a child window of its own over the client area. A window that GL has
    // swapped may not take a flip-model chain, and this way the setting can change while it runs.
    HWND child = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain2* chain = nullptr;
    HANDLE waitable = nullptr;
    ID3D11Texture2D* shared = nullptr;  // GL draws it, D3D copies it to the back buffer
    HANDLE gl_dev = nullptr, gl_obj = nullptr;
    GLuint shared_tex = 0, shared_fbo = 0;
    GLuint color = 0, fbo = 0;          // what the frame is drawn in: GL's rows run bottom up
    int w = 0, h = 0;
    std::deque<std::pair<UINT, uint32_t>> sent;  // DXGI's present count, our frame
    UINT last_shown = 0;

    HANDLE(WINAPI* open_device)(void*) = nullptr;
    BOOL(WINAPI* close_device)(HANDLE) = nullptr;
    HANDLE(WINAPI* register_object)(HANDLE, void*, GLuint, GLenum, GLenum) = nullptr;
    BOOL(WINAPI* unregister_object)(HANDLE, HANDLE) = nullptr;
    BOOL(WINAPI* lock_objects)(HANDLE, GLint, HANDLE*) = nullptr;
    BOOL(WINAPI* unlock_objects)(HANDLE, GLint, HANDLE*) = nullptr;
};
Dxgi d;
constexpr UINT kChainFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
constexpr GLenum kWriteDiscard = 0x0002;  // WGL_ACCESS_WRITE_DISCARD_NV

// Says so when it did. The callers with only GetLastError return false whatever it holds.
bool failed(const char* what, HRESULT hr) {
    if (SUCCEEDED(hr)) return false;
    fprintf(stderr, "[present] %s failed (%08lX)\n", what, (unsigned long)hr);
    return true;
}

LRESULT CALLBACK child_proc(HWND wnd, UINT m, WPARAM a, LPARAM b) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;  // the mouse is the parent's
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcW(wnd, m, a, b);
}

void dxgi_drop_size() {
    if (d.gl_obj) d.unregister_object(d.gl_dev, d.gl_obj);
    d.gl_obj = nullptr;
    release(d.shared);
    if (d.fbo) glDeleteFramebuffers(1, &d.fbo);
    if (d.shared_fbo) glDeleteFramebuffers(1, &d.shared_fbo);
    if (d.color) glDeleteTextures(1, &d.color);
    if (d.shared_tex) glDeleteTextures(1, &d.shared_tex);
    d.fbo = d.shared_fbo = d.color = d.shared_tex = 0;
    d.w = d.h = 0;
}

void dxgi_close() {
    dxgi_drop_size();
    if (d.gl_dev) d.close_device(d.gl_dev);
    if (d.waitable) CloseHandle(d.waitable);
    release(d.chain);
    if (d.ctx) d.ctx->ClearState(), d.ctx->Flush();
    release(d.ctx);
    release(d.dev);
    if (d.child) DestroyWindow(d.child);
    d = Dxgi{};
}

bool dxgi_open(SDL_Window* win, int w, int h) {
    const auto gl = [](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(SDL_GL_GetProcAddress(name));
        return fn != nullptr;
    };
    // (SDL_GL_ExtensionSupported looks only at GL's own list, where a WGL extension is not.)
    if (!gl(d.open_device, "wglDXOpenDeviceNV") || !gl(d.close_device, "wglDXCloseDeviceNV") || !gl(d.register_object, "wglDXRegisterObjectNV") ||
        !gl(d.unregister_object, "wglDXUnregisterObjectNV") || !gl(d.lock_objects, "wglDXLockObjectsNV") ||
        !gl(d.unlock_objects, "wglDXUnlockObjectsNV")) {
        fprintf(stderr, "[present] the GL driver has no WGL_NV_DX_interop2\n");
        return false;
    }
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info)) return false;
    // Loaded when first wanted, so a host without it still starts.
    static const HMODULE lib = LoadLibraryW(L"d3d11.dll");
    const auto create = lib ? (PFN_D3D11_CREATE_DEVICE)(void*)GetProcAddress(lib, "D3D11CreateDevice") : nullptr;
    if (!create) return false;
    if (failed("D3D11CreateDevice", create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                           D3D11_SDK_VERSION, &d.dev, nullptr, &d.ctx)))
        return false;
    static const ATOM cls = [] {
        WNDCLASSW c = {};
        c.lpfnWndProc = child_proc;
        c.hInstance = GetModuleHandleW(nullptr);
        c.lpszClassName = L"gcn_present";
        return RegisterClassW(&c);
    }();
    // Disabled, so it never takes the focus or a click. Shown only as far as its parent is.
    d.child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, cls ? L"gcn_present" : nullptr, L"", WS_CHILD | WS_VISIBLE | WS_DISABLED, 0, 0, w, h,
                              info.info.win.window, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!d.child) {
        failed("CreateWindowEx", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    IDXGISwapChain1* chain = nullptr;
    HRESULT hr = d.dev->QueryInterface(IID_PPV_ARGS(&dxgi));
    if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 c = {};
        c.Width = (UINT)w;
        c.Height = (UINT)h;
        c.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        c.SampleDesc.Count = 1;
        c.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        c.BufferCount = 3;  // one shown, one waiting, one to draw
        c.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        c.Flags = kChainFlags;
        hr = factory->CreateSwapChainForHwnd(d.dev, d.child, &c, nullptr, nullptr, &chain);
    }
    if (SUCCEEDED(hr)) hr = chain->QueryInterface(IID_PPV_ARGS(&d.chain));
    if (SUCCEEDED(hr)) hr = d.chain->SetMaximumFrameLatency(1);
    release(chain);
    release(factory);
    release(adapter);
    release(dxgi);
    if (failed("the swap chain", hr)) return false;
    d.waitable = d.chain->GetFrameLatencyWaitableObject();
    if (!(d.gl_dev = d.open_device(d.dev))) {
        failed("wglDXOpenDeviceNV", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    return true;
}

bool dxgi_size(int w, int h) {
    if (w == d.w && h == d.h) return true;
    const bool had = d.w != 0;
    dxgi_drop_size();
    SetWindowPos(d.child, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE);
    if (had) {
        d.ctx->ClearState();
        if (failed("ResizeBuffers", d.chain->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, kChainFlags))) return false;
    }
    D3D11_TEXTURE2D_DESC t = {};
    t.Width = (UINT)w;
    t.Height = (UINT)h;
    t.MipLevels = t.ArraySize = t.SampleDesc.Count = 1;
    t.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (failed("the shared texture", d.dev->CreateTexture2D(&t, nullptr, &d.shared))) return false;
    glGenTextures(1, &d.shared_tex);
    d.gl_obj = d.register_object(d.gl_dev, d.shared, d.shared_tex, GL_TEXTURE_2D, kWriteDiscard);
    if (!d.gl_obj) {
        failed("wglDXRegisterObjectNV", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    glGenTextures(1, &d.color);
    glBindTexture(GL_TEXTURE_2D, d.color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &d.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, d.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d.color, 0);
    const bool whole = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glGenFramebuffers(1, &d.shared_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    d.w = w;
    d.h = h;
    return whole;
}

// When the display last took one of our frames, for the log.
void dxgi_shown(uint32_t frame) {
    if (!latency::on()) return;
    UINT id = 0;
    if (SUCCEEDED(d.chain->GetLastPresentCount(&id))) d.sent.push_back({id, frame});
    while (d.sent.size() > 32) d.sent.pop_front();
    DXGI_FRAME_STATISTICS s = {};
    if (FAILED(d.chain->GetFrameStatistics(&s)) || !s.SyncQPCTime.QuadPart || s.PresentCount == d.last_shown) return;
    d.last_shown = s.PresentCount;
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    const int64_t at =
        now_ns() - (int64_t)((double)(now.QuadPart - s.SyncQPCTime.QuadPart) * 1e9 / (double)f.QuadPart);
    for (const auto& [count, sent] : d.sent)
        if (count == s.PresentCount) latency::shown(sent, at);
}

bool dxgi_present(uint32_t frame) {
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    if (!d.lock_objects(d.gl_dev, 1, &d.gl_obj)) {
        failed("wglDXLockObjectsNV", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, d.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, d.shared_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d.shared_tex, 0);
    glBlitFramebuffer(0, 0, d.w, d.h, 0, d.h, d.w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, d.fbo);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    d.unlock_objects(d.gl_dev, 1, &d.gl_obj);
    ID3D11Texture2D* back = nullptr;
    if (failed("GetBuffer", d.chain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    d.ctx->CopyResource(back, d.shared);
    back->Release();
    // Interval 0: at the next refresh the newest frame is shown, and one still waiting is not.
    // It never waits for the display. The waitable object is taken when it is there, and not
    // waited for: a wait would only hold a newer frame back.
    if (d.waitable) WaitForSingleObject(d.waitable, 0);
    const HRESULT hr = d.chain->Present(0, 0);
    if (failed("Present", hr)) return false;
    dxgi_shown(frame);
    return true;
}
#else
struct { unsigned fbo = 0; } d;
void dxgi_close() {}
bool dxgi_open(SDL_Window*, int, int) { return false; }
bool dxgi_size(int, int) { return false; }
bool dxgi_present(uint32_t) { return false; }
#endif

void leave_direct() {
    dxgi_close();
    gx::render_set_output_fbo(0);
}

void set_mode(SDL_Window* win, int mode, int w, int h) {
    if (g_mode == Direct) leave_direct();
    gx::set_frame_hold(nullptr);
    g_mode = mode;
    if (mode == Direct && !dxgi_open(win, w, h)) {
        fprintf(stderr, "[present] no direct presentation here: the driver's swap is used\n");
        leave_direct();
        g_mode = Driver;
    }
    if (g_mode == Wait) gx::set_frame_hold(hold_guest);
}

}  // namespace

void begin(SDL_Window* win, int w, int h) {
    static int wanted = Driver;  // what the setting was, so that a mode that failed is tried once
    if (w <= 0 || h <= 0) return;
    if (s_mode.get() != wanted) set_mode(win, wanted = s_mode.get(), w, h);
    if (g_mode != Direct) return;
    if (dxgi_size(w, h)) gx::render_set_output_fbo(d.fbo);
    else set_mode(win, Driver, w, h);
}

unsigned framebuffer() { return g_mode == Direct ? d.fbo : 0; }

bool swap(SDL_Window* win) {
    const uint32_t frame = gx::present_count();
    if (g_mode == Direct) {
        if (dxgi_present(frame)) {
            stamp_swap(frame);
            return true;
        }
        set_mode(win, Driver, 0, 0);  // this frame is lost; the next goes the old way
        return false;
    }
    SDL_GL_SwapWindow(win);
    stamp_swap(frame);
    if (g_mode == Wait) {
        const GLsync f = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glClientWaitSync(f, GL_SYNC_FLUSH_COMMANDS_BIT, 25000000);
        glDeleteSync(f);
    }
    return true;
}

void frame_done(uint32_t frame) {
    if (g_mode != Wait) return;
    {
        std::lock_guard<std::mutex> lk(g_done_mutex);
        g_done_frame = frame;
    }
    g_done_cv.notify_all();
}

void shutdown() {
    gx::set_frame_hold(nullptr);
    if (g_mode == Direct) leave_direct();
    g_mode = Driver;
}

}  // namespace present
