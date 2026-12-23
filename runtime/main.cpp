// Entry point and SDL frontend: window, input, audio. The main thread executes GX
// batches produced by the guest thread.
#include "runtime.h"
#include "platform.h"
#include "input_script.h"
#include "input_log.h"
#include "input_map.h"
#include "input_ports.h"
#include "gx/render_gl.h"
#include "gx/gl.h"
#include "hw/pad.h"
#include "vr_game.h"
#include "telemetry.h"
#include "record.h"
#include "overlay.h"
#include "present.h"
#include "settings.h"
#include "netplay.h"
#include "netplay_screens.h"
#include "mods.h"
#include "save_data.h"
#ifdef GCN_OPENXR
#include "xr_desktop.h"
#endif
#ifdef _WIN32
// Console app: keep our own main() rather than SDL2main's WinMain shim.
#define SDL_MAIN_HANDLED
#endif
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <string>
#include <thread>
#include <vector>
#include "latency.h"

uint32_t boot_load(const char* iso_path);
void debug_dump_threads();
void debug_sampler_start();
bool write_png(const char* path, const uint8_t* rgba, int w, int h);

// ---------------------------------------------------------------------------
// --eye renders through the stereo path into an offscreen target and shows that in the
// window instead of the flat frame: the eye sits where the game's camera is, looking
// straight ahead with a 90 degree field, so a VR change can be looked at here before it
// goes anywhere near a headset. --first-person puts the eye wherever the game project's
// eye hook says (render_set_first_person), on the player's vehicle for a racing game.
// --dump-dir/--dump-every write the eye's frames as PNGs.
// ---------------------------------------------------------------------------
static bool g_eye_mode = false;
static GLuint g_eye_fbo, g_eye_tex, g_eye_depth;
static const int kEyeW = 960, kEyeH = 720;
// The game's VR settings (eye_init), for the eye's planes and the HUD frame's placement.
static VrConfig g_eye_cfg;

static void eye_init() {
    glGenTextures(1, &g_eye_tex);
    glBindTexture(GL_TEXTURE_2D, g_eye_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kEyeW, kEyeH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenRenderbuffers(1, &g_eye_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_eye_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, kEyeW, kEyeH);
    glGenFramebuffers(1, &g_eye_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_eye_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_eye_tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_eye_depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fatal("eye fbo incomplete");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    // The game's VR settings as a headset would have them -- its defaults, then ./vr.txt --
    // so the preview shows what the game's hooks do: its world pitch, its depth layers and
    // what its eye filter leaves out.
    const VrConfig& c = g_eye_cfg = vr::load_config(".");
    gx::render_set_world_pitch(c.world_pitch_deg * 3.14159265f / 180.0f);
    gx::render_set_depth_layers(c.background_band, c.foreground_band, c.foreground_scale, c.hud_band, c.hud_band_scale);
    gx::render_set_hud_push(c.hud_push_below, c.hud_push_to);
    gx::render_set_view_space_world(c.view_space_world);
    gx::render_set_eye_filter(vr::game_hooks().eye_filter);
    gx::render_set_vr_morph(1.0f, nullptr);
}

// Column-major, as glUniformMatrix4fv takes them. The view is the identity: the eye is
// wherever the renderer's world transform puts it.
static void eye_matrices(float* proj, float* view, float* hud) {
    const float fov = 1.0f;   // tan(45 deg): a 90 degree vertical field
    const float aspect = (float)kEyeW / (float)kEyeH;
    const float u = g_eye_cfg.units_per_metre;
    const float n = g_eye_cfg.near_m * u, f = g_eye_cfg.far_m * u;
    memset(proj, 0, 16 * sizeof(float));
    proj[0] = 1.0f / (fov * aspect);
    proj[5] = 1.0f / fov;
    proj[10] = -(f + n) / (f - n);
    proj[11] = -1.0f;
    proj[14] = -(2.0f * f * n) / (f - n);
    memset(view, 0, 16 * sizeof(float));
    view[0] = view[5] = view[10] = view[15] = 1.0f;
    gx::render_hud_frame(g_eye_cfg.hud_distance_m * u, fov, g_eye_cfg.hud_scale, g_eye_cfg.hud_height_m * u,
                         g_eye_cfg.hud_pitch_deg * 3.14159265f / 180.0f, hud);
}

static void eye_dump(uint32_t n) {
    std::vector<uint8_t> px((size_t)kEyeW * kEyeH * 4), fl(px.size());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
    glReadPixels(0, 0, kEyeW, kEyeH, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const size_t stride = (size_t)kEyeW * 4;
    for (int y = 0; y < kEyeH; y++) memcpy(&fl[y * stride], &px[(size_t)(kEyeH - 1 - y) * stride], stride);
    for (size_t i = 3; i < fl.size(); i += 4) fl[i] = 255;
    char path[512];
    snprintf(path, sizeof(path), "%s/eye_%05u.png", gx::g_dump_dir, n);
    write_png(path, fl.data(), kEyeW, kEyeH);
}

// Stringify, to quote the required GL version in a message without a format argument.
#define GCN_STR_(x) #x
#define GCN_STR(x) GCN_STR_(x)

static void on_interrupt() {
    // GCN_RAM_DUMP=<path>: the guest RAM at the interrupt, for reading the game's state offline.
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        FILE* f = fopen(path, "wb");
        if (!f) perror("GCN_RAM_DUMP");
        else { fwrite(g_mem, 1, RAM_SIZE, f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    plat_watchdog(2, 2);  // never hang in here (stdio locks may be held by other threads)
    netplay::shutdown();
    input_log_end();
    input_map_shutdown();  // a wheel left pushing is a wheel pushing at nobody
    debug_dump_threads();
    fflush(stderr);
    plat_exit_now(1);
}

static void on_fault(const void* fault_addr, int code) {
    if (const char* path = getenv("GCN_RAM_DUMP")) {
        if (FILE* f = fopen(path, "wb")) { fwrite(g_mem, 1, RAM_SIZE, f); fclose(f); fprintf(stderr, "RAM written to %s\n", path); }
    }
    uintptr_t a = (uintptr_t)fault_addr;
    char msg[128];
    if (a >= (uintptr_t)g_mem && a < (uintptr_t)g_mem + 0x40000000)
        snprintf(msg, sizeof(msg), "FAULT: guest memory access at (addr & 0x3FFFFFFF) = %08lX", (unsigned long)(a - (uintptr_t)g_mem));
    else
        snprintf(msg, sizeof(msg), "FAULT: host address %p (code %d)", fault_addr, code);
    plat_watchdog(2, 2);
    plat_record_fatal(msg);  // the one line, where a trimmed log cannot lose it
    fprintf(stderr, "\n%s\n", msg);
    input_log_end();
    input_map_shutdown();
    plat_backtrace_print();
    debug_dump_threads();
    fflush(stderr);
    plat_exit_now(1);
}

bool audio_open();
void audio_pause(bool on);

// ---------------------------------------------------------------------------
// Input: the keyboard and each game controller on its own port, and controls.txt
// (input_ports.h, input_map.h)
// ---------------------------------------------------------------------------
// Port 1 as the desktop drives it, merged into `p`, for a headset's frontend to share
// (xr_desktop.cpp).
static void merge_desktop_pad(PadState& p) { input_ports::merge(0, p); }

static void update_pad() { input_ports::update(); }


static SDL_Window* g_win;

// F11 or Alt+Enter: borderless fullscreen on the window's display, and back.
static void toggle_fullscreen() {
    const bool full = SDL_GetWindowFlags(g_win) & SDL_WINDOW_FULLSCREEN_DESKTOP;
    SDL_SetWindowFullscreen(g_win, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

// F9 or a controller's right stick click: a marker in the input log at the frame on screen
// (input_log_mark), for a later look at what the player saw there. The GameCube pad has no
// stick clicks, so the click is free unless controls.txt maps it; F9 goes no further.
// A second mark within half a second of the last is dropped: one click can arrive twice when
// two devices report it (a pad and the virtual pad a launcher's input layer adds for it).
static bool mark_event(const SDL_Event& e) {
    const bool key = e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.scancode == SDL_SCANCODE_F9;
    const bool click = e.type == SDL_CONTROLLERBUTTONDOWN && e.cbutton.button == SDL_CONTROLLER_BUTTON_RIGHTSTICK;
    if (!key && !click) return false;
    static Uint32 last = 0;
    static bool have_last = false;
    const Uint32 now = SDL_GetTicks();
    if (have_last && now - last < 500) return key;
    last = now;
    have_last = true;
    char text[32];
    if (const int n = input_log_mark(gx::present_count())) snprintf(text, sizeof text, "Marked (%d)", n);
    else snprintf(text, sizeof text, "Not recording: no mark");
    overlay::toast(text);
    return key;
}

// Why the game quits, for the log (saves/last-run.log): a window that only disappears says
// nothing else. quit_note() prints the first cause seen, with the time and the frame, and
// flushes, since plat_exit_now() leaves without flushing stderr.
uint32_t gx_frames_submitted();  // gx/xf.cpp
static bool g_quit_noted = false;
static void quit_note(const char* why) {
    if (g_quit_noted) return;
    g_quit_noted = true;
    const time_t t = time(nullptr);
    char when[32] = "?";
    if (const struct tm* lt = localtime(&t)) strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", lt);
    fprintf(stderr, "[quit] %s  %s, frame %u\n", when, why, (unsigned)gx_frames_submitted());
    fflush(stderr);
}

#ifdef _WIN32
// The window messages behind SDL_QUIT. SC_CLOSE comes from the window's own controls (the X,
// Alt+F4, the taskbar's Close); a WM_CLOSE without it was sent by another program; the end of
// a session is Windows signing out, shutting down or restarting. The numbers are winuser.h's.
static const char* g_close_source = nullptr;
static void SDLCALL window_message_hook(void*, void*, unsigned int msg, Uint64 wparam, Sint64 lparam) {
    constexpr unsigned kClose = 0x0010, kQueryEndSession = 0x0011, kEndSession = 0x0016, kSysCommand = 0x0112;
    constexpr Uint64 kScClose = 0xF060;
    if (msg == kSysCommand && (wparam & 0xFFF0) == kScClose)
        g_close_source = "the window's close control (the X, Alt+F4 or the taskbar's Close)";
    else if (msg == kClose && !g_close_source)
        g_close_source = "a close request from another program (WM_CLOSE without the window's close control)";
    else if (msg == kQueryEndSession || (msg == kEndSession && wparam))
        g_close_source = (lparam & 0x80000000LL) ? "Windows signing out (end of session)" : "Windows shutting down or restarting (end of session)";
}
#endif

// The window's events. False once the user has asked to quit.
static bool pump_events() {
    SDL_Event e;
    bool running = true;
    while (SDL_PollEvent(&e)) {
        input_map_event(e);
        if (mark_event(e)) continue;
        if (overlay::handle_event(e)) continue;  // F1, Esc, Back, and everything while the menu is open
        if (e.type == SDL_KEYDOWN && !e.key.repeat && g_win &&
            (e.key.keysym.scancode == SDL_SCANCODE_F11 ||
             (e.key.keysym.scancode == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT))))
            toggle_fullscreen();
        input_ports::event(e);
        if (e.type == SDL_QUIT) {
            running = false;
#ifdef _WIN32
            char why[192];
            snprintf(why, sizeof(why), "the window was closed: %s",
                     g_close_source ? g_close_source : "no close message seen (SDL_QUIT)");
            quit_note(why);
#else
            quit_note("the window was closed (SDL_QUIT)");
#endif
        } else if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) {
            running = false;
            quit_note("Esc (with Esc quits the game on, or before the menu is ready)");
        }
    }
    if (overlay::quit_requested()) quit_note("the menu's Quit (Quit, Exit to Desktop or Update now)");
    return running && !overlay::quit_requested();
}

// ---- netplay's screens (netplay_screens.h) ----
using ScreenChoice = netplay_screens::Choice;
static ScreenChoice g_choice;
// Shows a screen until the player chooses or `over` says so (then None).
static ScreenChoice run_screen(SDL_Window* win, void (*draw)(), bool (*over)()) {
    overlay::set_screen(true);
    g_choice = ScreenChoice::None;
    while (g_choice == ScreenChoice::None && !(over && over())) {
        if (!pump_events()) { g_choice = ScreenChoice::Quit; break; }
        int dw, dh;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        present::begin(win, dw, dh);
        overlay::draw_screen(dw, dh, draw);
        present::swap(win);
        SDL_Delay(8);
    }
    overlay::set_screen(false);
    return g_choice;
}
static void draw_connect_screen() { g_choice = netplay_screens::draw_connect(); }
static void draw_end_screen() { g_choice = netplay_screens::draw_end(); }
// The game cannot go on in this process: it starts again, or quits.
[[noreturn]] static void leave_session(ScreenChoice c) {
    if (c == ScreenChoice::Quit) {
        netplay::shutdown();
        overlay::shutdown();
        input_log_end();
        input_map_shutdown();
        fflush(stderr);
        plat_exit_now(0);
    }
    input_map_shutdown();
    netplay_screens::restart(c);
}
static std::atomic<bool> g_connect_over{false};
// netplay::connect with its screen. It returns only with a session.
static void connect_with_screen(SDL_Window* win, const char* iso, const std::string& real_card, std::string& card) {
    static bool ok;
    std::thread([&] {
        // A host may wait long for its friend; a joiner's host should be there now.
        ok = netplay::connect(iso, real_card.c_str(), card, netplay::player() == 0 ? 3600 : 90);
        g_connect_over = true;
    }).detach();
    auto over = [] { return g_connect_over.load() || netplay::has_ended(); };
    const ScreenChoice c = run_screen(win, draw_connect_screen, over);
    if (c != ScreenChoice::None && !over()) {
        // Until the thread is out of the router's answer: its mapping has to go again.
        // Whatever the player presses meanwhile, it was asked for already.
        netplay::cancel();
        while (!over()) run_screen(win, draw_connect_screen, over);
    }
    if (c != ScreenChoice::None) leave_session(c);
    if (netplay::has_ended()) leave_session(run_screen(win, draw_end_screen, nullptr));
    if (!ok) leave_session(run_screen(win, draw_connect_screen, nullptr));
}

// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    // The game resetting the console starts it again in a fresh process, as a power cycle
    // would -- except in a replay, which would only replay itself from the start again.
    static char** s_argv = argv;
    // First, so that everything after reaches a file when nothing else would keep it.
    plat_log_init(g_save_dir ? g_save_dir : "saves");
    set_reset_handler([](uint32_t, uint32_t) {
        if (input_replay_active()) return;
        netplay::shutdown();
        plat_relaunch(s_argv);
    });
    // Default: the image the build was configured with, else the first image in ./rom
    std::string iso_default = GCN_DEFAULT_ISO;
    if (!plat_readable(iso_default.c_str())) iso_default = plat_find_file("rom", ".iso");
    if (iso_default.empty()) iso_default = plat_find_file("rom", ".ciso");
    const char* iso = iso_default.c_str();
    bool headless = false, hidden = false, input_log = true, first_person = false, fast = false, vr = false, fullscreen = false;
    bool fast_forward = false;
    std::string input_log_dir, replay_dir;
    // --record=<file>[ --record-size=WxH]: a movie of the window with the game's audio (record.h).
    const char* record_to = nullptr;
    int record_w = 2560, record_h = 1440;
    const char* controls = "controls.txt";
    bool test_ffb = false;
    // --telemetry[=host:port]: the game's motion to a motion platform (telemetry.h).
    const char* telemetry_to = getenv("GCN_TELEMETRY");
    // --scale=N, a fraction too (2.25), or --scale=window: the internal resolution, as the
    // settings graphics.internal_scale and graphics.match_window. Not given: the settings.
    const char* scale_arg = nullptr;
    // --window=WxH: the window's size at startup, instead of 960 lines at the aspect.
    int window_w = 0, window_h = 0;
    // --aspect=16:9 (or 1.78): widescreen, gx::render_set_aspect. GCN_ASPECT likewise.
    const char* aspect = getenv("GCN_ASPECT");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log-all")) for (auto& e : g_log_enabled) e = true;
        else if (!strncmp(argv[i], "--log=", 6)) {
            if (!log_enable_list(argv[i] + 6)) { fprintf(stderr, "--log: unknown category in %s (cpu,os,hw,dvd,gx,vi,si,exi,dsp,ai,thr)\n", argv[i] + 6); return 1; }
        }
        else if (!strcmp(argv[i], "--eye")) g_eye_mode = true;
        else if (!strcmp(argv[i], "--vr")) vr = true;
        else if (!strcmp(argv[i], "--list-controls")) return input_map_probe();
        else if (!strcmp(argv[i], "--list-settings")) return settings::list(stdout);
        else if (settings::parse_arg(argv[i])) {}  // --set=<key>=<value>, --settings=<path>
        else if (netplay::parse_arg(argv[i])) {}   // --netplay-host/join/online/delay/pad (netplay.h)
        else if (!strcmp(argv[i], "--test-ffb")) test_ffb = true;
        else if (!strncmp(argv[i], "--controls=", 11)) controls = argv[i] + 11;
        else if (!strcmp(argv[i], "--telemetry")) telemetry_to = "";
        else if (!strncmp(argv[i], "--telemetry=", 12)) telemetry_to = argv[i] + 12;
        else if (!strcmp(argv[i], "--first-person")) first_person = true;
        else if (!strcmp(argv[i], "--no-input-log")) input_log = false;
        else if (!strncmp(argv[i], "--input-log=", 12)) input_log_dir = argv[i] + 12;
        else if (!strncmp(argv[i], "--replay=", 9)) replay_dir = argv[i] + 9;
        else if (!strcmp(argv[i], "--sample")) debug_sampler_start();
        else if (!strcmp(argv[i], "--no-music")) { void audio_mute_music(bool); audio_mute_music(true); }
        else if (!strncmp(argv[i], "--record=", 9)) record_to = argv[i] + 9;
        else if (!strncmp(argv[i], "--record-size=", 14)) sscanf(argv[i] + 14, "%dx%d", &record_w, &record_h);
        else if (!strcmp(argv[i], "--headless")) headless = true;
        else if (!strcmp(argv[i], "--hidden")) hidden = true;
        else if (!strcmp(argv[i], "--fullscreen")) fullscreen = true;
        else if (!strcmp(argv[i], "--fast")) fast = true;
        else if (!strcmp(argv[i], "--fast-forward")) fast_forward = true;
        else if (!strcmp(argv[i], "--cull-swap")) gx::g_cull_swap = true;
        else if (!strncmp(argv[i], "--scale=", 8)) scale_arg = argv[i] + 8;
        else if (!strncmp(argv[i], "--window=", 9)) sscanf(argv[i] + 9, "%dx%d", &window_w, &window_h);
        else if (!strncmp(argv[i], "--aspect=", 9)) aspect = argv[i] + 9;
        else if (!strncmp(argv[i], "--dump-dir=", 11)) { gx::g_dump_dir = argv[i] + 11; gx::g_keep_every_frame = true; }
        else if (!strncmp(argv[i], "--dump-every=", 13)) gx::g_dump_every = atoi(argv[i] + 13);
        else if (!strncmp(argv[i], "--save-dir=", 11)) g_save_dir = argv[i] + 11;
        else if (argv[i][0] != '-') iso = argv[i];
    }
    netplay::take_request();  // from the menu, before this program was started again
    // --import-save=<file or folder> [--force], --export-save=<folder>, --backup-save,
    // --list-backups, --restore-save=<backup>: the memory card's saves and backups, then exit
    // (save_data.h).
    if (const int rc = save_data::run_command_line(argc, argv); rc >= 0) return rc;
    if (test_ffb) return input_map_test_ffb(controls);
    if (const int rc = netplay::run_test(); rc >= 0) return rc;  // --netplay-fuzz, --netplay-portmap-test
    netplay::clean_router();
    if (aspect && *aspect) {
        float w = 0.0f, h = 0.0f;
        const int n = sscanf(aspect, "%f:%f", &w, &h);
        const float a = n == 2 && h > 0.0f ? w / h : w;
        if (!(a > 0.0f)) {
            fprintf(stderr, "--aspect: expected W:H or a ratio, such as 16:9 or 1.78, not %s\n", aspect);
            return 1;
        }
        gx::render_set_aspect(a);
    }
    float scale = 0.0f;
    bool match_window = false;
    if (scale_arg) {
        char* end = nullptr;
        if (!strcmp(scale_arg, "window")) match_window = true;
        else if (!((scale = strtof(scale_arg, &end)) >= 1.0f) || end == scale_arg || *end) {
            fprintf(stderr, "--scale: expected a multiple of the console's resolution from 1 to %d (2, 2.25), or "
                            "window, not %s\n", gx::kMaxInternalScale, scale_arg);
            return 1;
        }
    }
    // settings.txt, under the command line's own flags (overlay.h). A replay is nobody's first
    // start: it names a settings file that isn't there to be free of this PC's.
    if (!replay_dir.empty()) settings::no_first_start();
    overlay::startup(argv, scale, match_window, fullscreen, aspect && *aspect);
    plat_install_crash_handlers(on_interrupt, on_fault);
    if (record_to && !record::start(record_to, record_w, record_h, 60)) return 1;
    if (telemetry_to && !telemetry::configure(telemetry_to)) {
        fprintf(stderr, "--telemetry: could not set up the telemetry socket\n");
        return 1;
    }
#ifndef GCN_OPENXR
    if (vr) {
        fprintf(stderr, "--vr: this build has no OpenXR frontend (GCN_OPENXR is off, or this platform has none).\n");
        return 1;
    }
#endif

    if (!plat_readable(iso)) {
        fprintf(stderr, "No game image found. Put your " GCN_GAME_TITLE " .iso or .ciso in rom/ or pass its path.\n");
        return 1;
    }
    mem_init();
    timing_init();
    if (fast) clock_set_scale(0);  // run as fast as the host allows; the game sees 60 Hz regardless
    input_script_init();

    // Every run records what the guest read from the controller, so that a route to
    // wherever something went wrong can be played back with --replay=<dir>. See
    // input_log.h. --no-input-log turns it off; --input-log=<dir> names the directory.
    // The memory card is snapshotted into the log, and a replay runs on a scratch copy
    // of that snapshot rather than the real card.
    // Netplay (netplay.h): the handshake, before the boot loader reads the card and the fonts.
    // Each side plays on an empty card that it makes itself, the same on both; a replay of either
    // side's input log starts from it too.
    // With the menu's screens the handshake waits for the window (connect_with_screen).
    const bool screens = netplay::wanted() && netplay::screens() && !headless;
    std::string netplay_card, real_card;
    if (netplay::wanted()) {
        if (!replay_dir.empty()) {
            fprintf(stderr, "--netplay-host/--netplay-join cannot run with --replay\n");
            return 1;
        }
        if (!clock_is_virtual()) {
            fprintf(stderr, "netplay needs the virtual clock (not GCN_CLOCK=host)\n");
            return 1;
        }
        mods::start(iso);
        netplay::add_check("mods", mods::summary);
        // The variables that change what the guest does (docs/diagnostics.md).
        netplay::add_check("GCN_CPU_SCALE", [] { const char* e = getenv("GCN_CPU_SCALE"); return std::string(e ? e : ""); });
        netplay::add_check("GCN_VI_RATE", [] { const char* e = getenv("GCN_VI_RATE"); return std::string(e ? e : ""); });
        // Not GCN_FONT_DIR: a path is no one else's business, and check_boot compares the fonts themselves.
        real_card = g_memcard_path ? g_memcard_path : std::string(g_save_dir ? g_save_dir : "saves") + "/memcard_a.raw";
        if (!screens) {
            if (!netplay::connect(iso, real_card.c_str(), netplay_card)) return netplay::fail_code();
            g_memcard_path = netplay_card.c_str();
        }
    }
    std::string replay_card;
    if (!replay_dir.empty()) {
        if (!input_replay_load(replay_dir, replay_card)) return 1;
        if (!replay_card.empty()) g_memcard_path = replay_card.c_str();
    }
    if (!netplay::wanted()) mods::start(iso);  // after the replay, whose log says which mods it had
    // A run on the player's own card (not a replay's or a netplay session's copy) backs it up
    // first, before the game can write to it. Settings are loaded by now (overlay::startup).
    if (!netplay::wanted()) save_data::start_backup();
    // --fast-forward: the replay as fast as the host allows, then real time from where it
    // ends, with the live controller, so a recorded route can be played on from its end.
    if (fast_forward) {
        if (replay_dir.empty()) {
            fprintf(stderr, "--fast-forward needs --replay=<dir>\n");
            return 1;
        }
        clock_fast_until_replay_end();
    }
    auto start_input_log = [&] {
        if (!input_log) return;
        if (input_log_dir.empty()) {
            char stamp[64];
            time_t now = time(nullptr);
            strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
            input_log_dir = std::string("saves/inputs/") + stamp;
            // Two players on one PC start in the same second.
            if (netplay::wanted()) input_log_dir += netplay::player() ? "-p2" : "-p1";
        }
        input_log_start(input_log_dir,
                        !netplay_card.empty() ? netplay_card : replay_card.empty() ? "saves/memcard_a.raw" : replay_card,
                        netplay::wanted() ? netplay::epoch() : 0);
    };
    if (!screens) start_input_log();

    if (headless) {
        uint32_t entry = boot_load(iso);
        if (netplay::wanted() && !netplay::check_boot()) return netplay::fail_code();
        threads_start_boot(entry);
        for (;;) {
            for (int port = 0; port < 4; port++) {
                PadState p;
                p.connected = port == 0 || (input_script_ports() >> port & 1);
                input_script_apply(p, port);
                pad_set_state(port, p);
            }
            auto b = gx::take_batch(5);  // discard
            (void)b;
        }
    }

#ifdef _WIN32
    SDL_SetMainReady();
#endif
    // Joysticks are read without the window's focus: in --vr the headset has it, and a
    // wheel or pedals have no reason to stop when another window is clicked.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_HAPTIC) != 0) fatal("SDL_Init: %s", SDL_GetError());
    input_map_load(controls);
    input_ports::init();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    const bool gl_debug = getenv("GCN_GL_DEBUG") != nullptr;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG |
                                                  (gl_debug ? SDL_GL_CONTEXT_DEBUG_FLAG : 0));
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    if (window_w <= 0 || window_h <= 0) {
        window_w = (int)lroundf(960 * gx::render_aspect());
        window_h = 960;
    }
    SDL_Window* win = SDL_CreateWindow(GCN_APP_LABEL, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       window_w, window_h, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                                       (hidden ? SDL_WINDOW_HIDDEN : 0) |
                                       (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
    if (!win) fatal("SDL_CreateWindow: %s", SDL_GetError());
    g_win = win;
#ifdef _WIN32
    SDL_SetWindowsMessageHook(window_message_hook, nullptr);
#endif
    // Ask for the newest core profile first: the renderer needs only GCN_GL_MAJOR.MINOR, but an
    // OpenXR runtime may want more of the context it shares (Meta's wants 4.0), and drivers
    // hand back exactly the version asked for.
    SDL_GLContext ctx = nullptr;
    static const int kTry[][2] = {{4, 6}, {4, 5}, {4, 3}, {4, 1}, {4, 0}};
    for (const auto& v : kTry) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, v[0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, v[1]);
        if ((ctx = SDL_GL_CreateContext(win))) break;
    }
    if (!ctx) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, GCN_GL_MAJOR);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, GCN_GL_MINOR);
        ctx = SDL_GL_CreateContext(win);
    }
    static const char* kGLHelp =
        "  The renderer needs an OpenGL " GCN_STR(GCN_GL_MAJOR) "." GCN_STR(GCN_GL_MINOR)
        " core profile. If this host only\n"
        "  offers legacy OpenGL (\"GDI Generic\" 1.1, typical for a VM with no GL driver),\n"
        "  install a GL implementation that provides it -- see docs/dev/graphics.md.";
    if (!ctx) fatal("SDL_GL_CreateContext: %s\n%s", SDL_GetError(), kGLHelp);
    SDL_GL_SetSwapInterval(0);
    // A legacy driver still "loads": it resolves the GL 1.1 exports and leaves every
    // 2.0+ entry point null, so check the version before handing off to the renderer.
    int glver = gl_load_with(SDL_GL_GetProcAddress);
    if (glver < GCN_GL_VERSION_MIN) {
        fatal("OpenGL %d.%d is too old (got \"%s\" / \"%s\")\n%s",
              glver / 10, glver % 10, glGetString(GL_VERSION) ? (const char*)glGetString(GL_VERSION) : "?",
              glGetString(GL_RENDERER) ? (const char*)glGetString(GL_RENDERER) : "?", kGLHelp);
    }
    LOG(LOG_GX, "GL: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    if (gl_debug) gl_debug_enable(SDL_GL_GetProcAddress);
    // Beside the memory card: both are state this machine accumulates for this game.
    plat_make_dirs("saves");
    gx::render_set_shader_cache("saves/shaders.bin");
#ifdef GCN_OPENXR
    // --vr: the headset takes over from here, the window staying up as a mirror.
    if (vr) {
        const int rc = xr_desktop_main({win, pump_events, merge_desktop_pad}, iso);
        record::finish();
        input_log_end();
        input_map_shutdown();
        threads_request_quit();
        plat_exit_now(rc);
    }
#endif
    gx::render_init(scale);
    overlay::init(win);
    if (g_eye_mode) eye_init();
    if (first_person) gx::render_set_first_person(true);
    if (gx::g_dump_dir) plat_make_dirs(gx::g_dump_dir);

    if (screens) {
        connect_with_screen(win, iso, real_card, netplay_card);
        g_memcard_path = netplay_card.c_str();
        start_input_log();
    }

    audio_open();

    uint32_t entry = boot_load(iso);
    if (netplay::wanted() && !netplay::check_boot()) {
        if (screens) leave_session(run_screen(win, netplay::has_ended() ? draw_end_screen : draw_connect_screen, nullptr));
        plat_exit_now(netplay::fail_code());
    }
    host_profile_start();
    threads_start_boot(entry);

    bool running = true;
    uint32_t frames = 0;
    const float theater_stereo_m = getenv("GCN_THEATER_STEREO") ? (float)atof(getenv("GCN_THEATER_STEREO")) : 0.0f;
    auto t0 = std::chrono::steady_clock::now();
    while (running) {
        if (netplay::has_ended()) {
            guest_pause(true);
            audio_pause(true);
            input_log_end();
            leave_session(run_screen(win, draw_end_screen, nullptr));
        }
        running = pump_events();
        update_pad();
        latency::pad_sampled();
        int dw, dh;
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        gx::render_set_window_size(dw, dh);
        present::begin(win, dw, dh);
        auto b = gx::take_batch(4);
        if (!b) {
            if (overlay::redraw(dw, dh)) present::swap(win);  // the menu, over a paused game
            continue;
        }
        // GCN_STEREOLOG=1: what the game's stereo hook (vr_game.h) would have a headset
        // show, whenever the answer changes, numbered as the frame dumps are.
        static const bool stereolog = getenv("GCN_STEREOLOG") != nullptr;
        if (stereolog && vr::game_hooks().wants_stereo) {
            static int last = -1;
            const int want = vr::game_hooks().wants_stereo(*b) ? 1 : 0;
            if (want != last) {
                last = want;
                fprintf(stderr, "[stereo] frame %u: %s\n", gx::present_count(), want ? "stereo" : "theater");
            }
        }
        bool presented;
        if (g_eye_mode) {
            float P[16], V[16], H[16];
            eye_matrices(P, V, H);
            gx::render_set_vr_eye(P, V, H);
            presented = gx::render_execute_eye(*b, g_eye_fbo, kEyeW, kEyeH, true);
            static uint32_t eye_frames = 0;
            eye_frames++;
            if (gx::g_dump_dir && gx::g_dump_every && eye_frames % gx::g_dump_every == 0) eye_dump(eye_frames);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, g_eye_fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, present::framebuffer());
            glBlitFramebuffer(0, 0, kEyeW, kEyeH, 0, 0, dw, dh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        } else if (theater_stereo_m > 0.0f &&
                   (!vr::game_hooks().wants_panel_pair || vr::game_hooks().wants_panel_pair(*b))) {
            // GCN_THEATER_STEREO=<metres>: the flat frame as the stereo pair a headset
            // would hang on its panel, the eyes that far apart; the window shows the right
            // eye's, and the frame dumps come in pairs (_l, _r). The panel is the headset
            // frontend's, 3.2 m wide (kQuadW there), in the game's units. A frame the game
            // wants flat (wants_panel_pair) is drawn flat, as the headset does.
            static const float u = [] {
                VrConfig d;
                if (vr::game_hooks().config_defaults) vr::game_hooks().config_defaults(d);
                gx::render_set_panel_band(d.panel_band);
                return d.units_per_metre;
            }();
            presented = gx::render_execute_stereo_pair(*b, present::framebuffer(), present::framebuffer(), theater_stereo_m * u, 3.2f * u);
        } else {
            presented = gx::render_execute(*b);
        }
        if (presented) {
            // macOS (GL on Metal) only presents correctly with the window framebuffer bound.
            glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
            if (record::active()) {
                int rw, rh;
                SDL_GL_GetDrawableSize(win, &rw, &rh);
                record::frame(present::framebuffer(), rw, rh);
            }
            overlay::draw(dw, dh);  // after the recording, which leaves the menu out
            // Unpaced (--fast, or --fast-forward until its replay ends), only every 8th frame
            // is presented. Presenting is held to the display's refresh rate even with the
            // swap interval at 0 (a driver's vsync, or the compositor's), which held a fast
            // replay to about that rate. Every frame is still rendered, since the guest may
            // wait on what rendering writes back (copies to RAM, EFB peeks).
            static uint32_t unpaced_frames = 0;
            if (clock_scale() > 0 || ++unpaced_frames % 8 == 0) {
                const auto swap_start = std::chrono::steady_clock::now();
                const bool shown = present::swap(win);
                const auto swapped = std::chrono::steady_clock::now();
                const int64_t swapped_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(swapped.time_since_epoch()).count();
                if (shown)
                    latency::presented(gx::present_count(),
                                       std::chrono::duration<double, std::milli>(swapped - swap_start).count(), swapped_ns);
            }
            present::frame_done(gx::present_count());
            frames++;
            auto now = std::chrono::steady_clock::now();
            double secs = std::chrono::duration<double>(now - t0).count();
            if (secs >= 2.0) {
                char title[128];
                snprintf(title, sizeof(title), GCN_APP_LABEL " - %.1f fps", frames / secs);
                SDL_SetWindowTitle(win, title);
                frames = 0;
                t0 = now;
            }
        }
    }
    quit_note("the main loop ended");
    present::shutdown();
    overlay::shutdown();
    record::finish();
    netplay::shutdown();
    input_log_end();
    input_map_shutdown();
    threads_request_quit();
    host_profile_dump();
    fflush(stderr);
    plat_exit_now(0);
}
