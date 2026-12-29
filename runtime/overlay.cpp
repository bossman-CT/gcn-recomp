// The in-game menu: input, pausing, drawing. See overlay.h; the generic pages are in
// overlay_pages.cpp, the entries they show in settings.h and menu.h.
#include "overlay.h"
#include "present.h"
#include "menu.h"
#include "settings.h"
#include "runtime.h"
#include "platform.h"
#include "input_log.h"
#include "input_ports.h"
#include "netplay.h"
#include "perf_overlay.h"
#include "update.h"
#include "gx/gl.h"
#include "gx/render_gl.h"
#include <SDL.h>
#include "imgui.h"
#include "imgui_internal.h"  // ClosePopupToLevel
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_sdl2.h"
#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

bool write_png(const char* path, const uint8_t* rgba, int w, int h);
void audio_pause(bool on);

namespace overlay {

// ---- the menu's own settings ----
static auto& s_pause = settings::toggle("menu.pause", "Game/Menu", "Pause the game while the menu is open", true)
                           .help("The game stops where it is while the menu is open, and its sound with it.");
static auto& s_keep_input =
    settings::toggle("menu.game_keeps_input", "Game/Menu", "Let the game keep the controller")
        .help("The game keeps running and reading the controller while the menu is open, for changing "
              "settings while playing. The game isn't paused, and the controller doesn't move around the menu.");
static auto& s_escape_quits = settings::toggle("menu.escape_quits", "Game/Menu", "Esc quits the game")
                                  .help("Esc quits at once instead of opening the menu. F1 still opens it.");
static auto& s_scale = settings::slider("menu.scale", "Game/Menu", "Menu size", 100, 50, 300)
                           .format("%d%%")
                           .help("On top of the size that suits the window's height.");
static auto& s_show_hint = settings::toggle("menu.show_hint", "Game/Menu", "Say how to open the menu at startup", true)
                               .help("A note for a few seconds when the game starts. It stops once the menu has been opened.");
static auto& s_show_dev = settings::toggle("dev.show_developer", "Developer/Options", "Show developer options")
                              .help("Shows the menu's entries meant for working on the game rather than playing it.");

// ---- state ----
static SDL_Window* g_win;
static char** g_argv;
static bool g_ready;                 // ImGui is set up
static bool g_open;
static bool g_quit;
static bool g_focus;                 // give the menu's window focus on the next frame
static bool g_paused;                // what was last asked of guest_pause and the audio
static std::string g_menu = "Game";  // the top menu shown
static std::string g_status;         // help for the item under the cursor or focus
static uint16_t g_mask[4];           // per port: buttons kept from the game until released (see filter_pad)
static uint32_t g_combo_since[4];    // per port: when L + R + Start went down, 0 while it isn't
static uint32_t g_start_ms;          // the first frame drawn, for the hint
static uint32_t g_dirty_since;       // when settings.txt was first found to need saving
static uint32_t g_last_redraw;
static float g_font_scale;           // the scale the font atlas was built at
// The last presented frame, kept while the menu is open to show again under it.
static GLuint g_frozen_fbo, g_frozen_tex;
static int g_frozen_w, g_frozen_h;
static bool g_have_frozen;
// Test switches (overlay.h).
static int g_open_at = -1;
static std::string g_open_menu, g_shot_dir;
static int g_shot_index, g_shot_wait;
static bool g_no_save;  // a test run (GCN_MENU_OPEN) leaves settings.txt alone
static bool g_asking;              // open for a game's question (menu::ask) rather than the menu
static bool g_page_asking;         // a menu page's question (menu::ask) is up, over the menu
static menu::Question g_question;

struct Draw { const char* path; void (*fn)(); uint32_t order; bool (*visible)(); };
static std::vector<Draw>& draws() { static auto* v = new std::vector<Draw>; return *v; }
void add_draw(const char* path, void (*fn)(), bool (*visible)()) {
    draws().push_back(Draw{path, fn, settings::next_order(), visible});
}

SDL_Window* window() { return g_win; }
bool quit_requested() { return g_quit; }
void request_quit() { g_quit = true; }

// A question always holds the game's pad, whatever the menu's own setting.
static bool captures_input() { return g_open && (!s_keep_input || g_asking || g_page_asking); }

// The guest and its sound paused exactly while the menu is open with pausing on, or, in
// netplay, while the other player has paused: the menu's pause goes to the other side too,
// and each side can end only its own (netplay.h).
static void sync_pause() {
    const bool mine = captures_input() && s_pause;
    if (netplay::active()) netplay::set_local_pause(mine);
    const bool want = mine || netplay::remote_paused();
    if (want == g_paused) return;
    g_paused = want;
    guest_pause(want);
    audio_pause(want);
}

void open(const char* which) {
    if (which) g_menu = which;
    if (g_open) return;
    g_open = true;
    menu::set_open(true);
    g_focus = true;
    if (g_ready) ImGui::GetIO().ClearInputKeys();
    SDL_ShowCursor(SDL_ENABLE);
    if (s_show_hint && !g_asking) s_show_hint.set(false);  // they've found it
    sync_pause();
}

void close() {
    if (!g_open) return;
    g_open = false;
    g_asking = g_page_asking = false;
    // A question left open goes with the menu; it would be up again when the menu opens.
    if (g_ready && ImGui::GetCurrentContext()->OpenPopupStack.Size > 0) ImGui::ClosePopupToLevel(0, false);
    menu::set_open(false);
    for (int i = 0; i < 4; i++) {
        g_mask[i] = 0xFFFF;  // whatever is held now (the button that closed it) stays with the menu
        g_combo_since[i] = 0;
    }
    sync_pause();
    if (!g_no_save) settings::save();
}

void reset_console() {
    settings::save();
    input_log_end();
    netplay::shutdown();  // the other player is told, and the router's mapping goes
    plat_relaunch(g_argv);
}

void startup(char** argv, float& scale, bool& match_window, bool& fullscreen, bool aspect_given) {
    g_argv = argv;
    settings::load();
    pages_startup(scale, match_window, fullscreen, aspect_given);
    update::start();  // a request on a thread of its own, when the game has set it up
    if (const char* e = getenv("GCN_MENU_OPEN"); e && *e) {
        g_open_at = atoi(e);
        if (const char* c = strchr(e, ':')) g_open_menu = c + 1;
        // A test leaves the player's settings.txt alone; one it names itself is saved as usual.
        g_no_save = settings::file_path() == "settings.txt";
    }
    if (const char* e = getenv("GCN_MENU_SHOT"); e && *e) {
        g_shot_dir = e;
        plat_make_dirs(g_shot_dir);
    }
}

void shutdown() {
    if (!g_no_save) settings::save();
}

// ---- fonts and style, at the window's scale ----

static float effective_scale(int h) {
    // A quarter step per 180 lines above 720, so the menu keeps its size on screen.
    const float base = std::max(1.0f, std::floor(h / 720.0f * 4.0f) / 4.0f);
    return base * (float)s_scale.get() / 100.0f;
}

static void build_style(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    ImFontConfig cfg;
    cfg.SizePixels = std::round(13.0f * scale);
    io.Fonts->AddFontDefault(&cfg);
    ImGui_ImplOpenGL3_DestroyFontsTexture();
    ImGui_ImplOpenGL3_CreateFontsTexture();
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    style.WindowRounding = 6.0f;
    style.FrameRounding = 3.0f;
    style.GrabRounding = 3.0f;
    style.WindowPadding = ImVec2(12, 12);
    style.ItemSpacing = ImVec2(8, 6);
    style.ScaleAllSizes(scale);
    ImGui::GetStyle() = style;
    g_font_scale = scale;
}

void init(SDL_Window* win) {
    g_win = win;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // the menu places itself; there is nothing to remember
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL2_InitForOpenGL(win, SDL_GL_GetCurrentContext());
    input_ports::set_filter(filter_pad);
    menu::set_quit(request_quit);
#ifdef GCN_GL_ES
    ImGui_ImplOpenGL3_Init("#version 300 es");
#else
    ImGui_ImplOpenGL3_Init("#version 330 core");
#endif
    g_ready = true;
}

// ---- input ----

static bool (*g_capture)(const SDL_Event&);
void set_capture(bool (*fn)(const SDL_Event& e)) { g_capture = fn; }
void set_gamepad_nav(bool on) {
    if (!g_ready) return;
    ImGuiIO& io = ImGui::GetIO();
    if (on) io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    else io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
}

static bool g_screen;
void set_screen(bool on) {
    g_screen = on;
    if (g_ready) ImGui::GetIO().ClearInputKeys();
    if (on) SDL_ShowCursor(SDL_ENABLE);
}

bool handle_event(const SDL_Event& e) {
    if (!g_ready) return false;
    if (g_screen) {
        if (e.type == SDL_QUIT || e.type == SDL_CONTROLLERDEVICEADDED || e.type == SDL_CONTROLLERDEVICEREMOVED ||
            e.type == SDL_WINDOWEVENT)
            return false;
        if (e.type == SDL_KEYDOWN && (e.key.keysym.scancode == SDL_SCANCODE_F11 ||
                                      (e.key.keysym.scancode == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT))))
            return false;
        ImGui_ImplSDL2_ProcessEvent(&e);
        return true;
    }
    if (g_capture && g_open && g_capture(e)) return true;
    if (e.type == SDL_QUIT || e.type == SDL_CONTROLLERDEVICEADDED || e.type == SDL_CONTROLLERDEVICEREMOVED ||
        e.type == SDL_WINDOWEVENT)
        return false;
    if (e.type == SDL_KEYDOWN && !e.key.repeat) {
        const SDL_Scancode k = e.key.keysym.scancode;
        if (k == SDL_SCANCODE_F11 || (k == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT))) return false;
        if (k == SDL_SCANCODE_F1) {
            g_open ? close() : open();
            return true;
        }
        if (k == SDL_SCANCODE_ESCAPE) {
            if (!g_open) {
                if (s_escape_quits) return false;
                open();
                return true;
            }
            // Esc closes a question first, then the menu.
            if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) close();
            else ImGui_ImplSDL2_ProcessEvent(&e);
            return true;
        }
    }
    if (e.type == SDL_CONTROLLERBUTTONDOWN) {
        const uint8_t b = e.cbutton.button;
        if (b == SDL_CONTROLLER_BUTTON_BACK) {
            g_open ? close() : open();
            return true;
        }
        if (b == SDL_CONTROLLER_BUTTON_START && captures_input() &&
            !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) {
            close();
            return true;
        }
    }
    if (!g_open) return false;
    ImGui_ImplSDL2_ProcessEvent(&e);
    switch (e.type) {
    case SDL_KEYDOWN: case SDL_KEYUP: case SDL_TEXTINPUT: case SDL_TEXTEDITING:
    case SDL_MOUSEMOTION: case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: case SDL_MOUSEWHEEL:
        return true;
    default:
        return false;
    }
}

void filter_pad(int port, PadState& p) {
    if (!g_ready || port < 0 || port > 3) return;
    uint16_t& mask = g_mask[port];
    uint32_t& combo_since = g_combo_since[port];
    // Holding L + R + Start for a second opens the menu, for a controller with no Back button.
    const uint16_t combo = PAD_L | PAD_R | PAD_START;
    if (!g_open && (p.buttons & combo) == combo) {
        const uint32_t now = SDL_GetTicks() | 1;
        if (!combo_since) combo_since = now;
        else if (now - combo_since >= 1000) open();
    } else {
        combo_since = 0;
    }
    if (captures_input()) {
        PadState rest;
        rest.connected = p.connected;
        p = rest;
        mask = 0xFFFF;
        return;
    }
    // Buttons held when the menu closed stay with it until they're let go, so the press
    // that closed it (A on Resume, Start, the combo) doesn't reach the game too.
    mask &= p.buttons;
    p.buttons &= (uint16_t)~mask;
    if (mask & PAD_L) p.trig_l = 0;
    if (mask & PAD_R) p.trig_r = 0;
}

// ---- the menu's tree ----

// An entry of a page: a setting, a button or something a page draws itself.
struct Entry {
    uint32_t order;
    settings::Setting* setting = nullptr;
    const menu::Button* button = nullptr;
    const menu::Note* note = nullptr;
    const Draw* draw = nullptr;
};
using Section = std::vector<Entry>;
using Page = std::map<std::string, Section>;       // by section ("" for none)
using Menu = std::map<std::string, Page>;          // by page ("" for entries on the menu itself)

static void split(const char* path, std::string& m, std::string& p, std::string& s) {
    const std::string full = path;
    const size_t a = full.find('/');
    m = full.substr(0, a);
    if (a == std::string::npos) return;
    const size_t b = full.find('/', a + 1);
    p = full.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
    if (b != std::string::npos) s = full.substr(b + 1);
}

static std::map<std::string, Menu> build_tree() {
    std::map<std::string, Menu> tree;
    auto put = [&](const char* path, Entry e) {
        std::string m, p, s;
        split(path, m, p, s);
        tree[m][p][s].push_back(e);
    };
    for (settings::Setting* s : settings::all()) {
        if (!s->visible() || ((s->flag_bits() & settings::Developer) && !s_show_dev)) continue;
        Entry e;
        e.order = s->order();
        e.setting = s;
        put(s->path(), e);
    }
    for (const menu::Button& b : menu::buttons()) {
        Entry e;
        e.order = b.order;
        e.button = &b;
        put(b.path, e);
    }
    for (const menu::Note& n : menu::notes()) {
        Entry e;
        e.order = n.order;
        e.note = &n;
        put(n.path, e);
    }
    for (const Draw& d : draws()) {
        if (d.visible && !d.visible()) continue;
        Entry e;
        e.order = d.order;
        e.draw = &d;
        put(d.path, e);
    }
    for (auto& [m, menu] : tree)
        for (auto& [p, page] : menu)
            for (auto& [s, section] : page)
                std::stable_sort(section.begin(), section.end(), [](const Entry& a, const Entry& b) { return a.order < b.order; });
    return tree;
}

// The top menus in the order shown: the fixed ones, a game's own before Developer and Help.
static std::vector<std::string> menu_order(const std::map<std::string, Menu>& tree) {
    static const char* kFirst[] = {"Game", "Graphics", "Controls", "Audio", "Enhancements", "Cheats"};
    static const char* kLast[] = {"Developer", "Help"};
    std::vector<std::string> out;
    for (const char* m : kFirst)
        if (tree.count(m)) out.push_back(m);
    for (const auto& [m, menu] : tree)
        if (std::find(std::begin(kFirst), std::end(kFirst), m) == std::end(kFirst) &&
            std::find(std::begin(kLast), std::end(kLast), m) == std::end(kLast))
            out.push_back(m);
    for (const char* m : kLast)
        if (tree.count(m)) out.push_back(m);
    return out;
}

static void note_status(const char* help, const char* extra = nullptr) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !ImGui::IsItemFocused()) return;
    g_status = help ? help : "";
    if (extra) g_status += (g_status.empty() ? "" : " ") + std::string(extra);
}

// In a netplay session both guests read the host's value of this setting, fixed at the start. Not of one that
// is each player's own there.
static bool hosts_value(const settings::Setting& s) {
    return netplay::active() && (s.flag_bits() & (settings::AffectsGuest | settings::PerPlayer)) == settings::AffectsGuest;
}
static const char kHostsValue[] = "In this match the host's setting counts for both players. A change is possible only before a match.";

static void draw_setting(settings::Setting& s, float scale) {
    ImGui::PushID(s.key());
    // A setting that is off for a reason of its own says that reason; any other shows the value in force.
    const bool own_enabled = s.enabled(), hosts = own_enabled && hosts_value(s);
    const bool enabled = own_enabled && !hosts;
    const double value = hosts ? s.read() : s.value();
    ImGui::BeginDisabled(!enabled);
    const char* label = s.label();
    switch (s.type()) {
    case settings::Type::Bool: {
        bool b = value != 0.0;
        if (ImGui::Checkbox(label, &b)) s.set_value(b ? 1.0 : 0.0);
        break;
    }
    case settings::Type::Int: {
        int v = (int)value;
        const char* fmt = s.format_text(value);
        ImGui::SetNextItemWidth(220.0f * scale);
        if (ImGui::SliderInt(label, &v, (int)s.lo(), (int)s.hi(), fmt ? fmt : "%d",
                             ImGuiSliderFlags_AlwaysClamp))
            s.set_value(v);
        break;
    }
    case settings::Type::Float: {
        float v = (float)value;
        ImGui::SetNextItemWidth(220.0f * scale);
        const char* fmt = s.format_text(value);
        if (!fmt) fmt = "%.2f";
        if (const double step = s.step_size(); step > 0.0) {
            // A slider over the steps, labelled with the value itself (any value, which a
            // file or --set may have put between two steps). Its label is ImGui's format,
            // so a % in it is doubled.
            const int n = (int)std::lround((s.hi() - s.lo()) / step);
            int i = (int)std::lround((value - s.lo()) / step);
            char text[64];
            snprintf(text, sizeof text, fmt, value);
            std::string shown;
            for (const char* p = text; *p; p++) shown += *p == '%' ? std::string("%%") : std::string(1, *p);
            if (ImGui::SliderInt(label, &i, 0, n, shown.c_str(), ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput))
                s.set_value(s.lo() + i * step);
            break;
        }
        if (ImGui::SliderFloat(label, &v, (float)s.lo(), (float)s.hi(), fmt, ImGuiSliderFlags_AlwaysClamp))
            s.set_value(v);
        break;
    }
    case settings::Type::Choice: {
        const auto& names = s.names();
        int v = (int)value;
        ImGui::SetNextItemWidth(220.0f * scale);
        if (ImGui::BeginCombo(label, names[(size_t)v])) {
            for (int i = 0; i < (int)names.size(); i++)
                if (ImGui::Selectable(names[(size_t)i], i == v)) s.set_value(i);
            ImGui::EndCombo();
        }
        break;
    }
    }
    std::string extra;
    if (hosts) extra = kHostsValue;
    else if (!enabled && s.disabled_why()) extra = s.disabled_why();
    if (s.flag_bits() & settings::Restart) extra += (extra.empty() ? "" : " ") + std::string("Takes effect after a restart.");
    if (s.overridden() && !hosts) extra += (extra.empty() ? "" : " ") + std::string("Set from the command line for this run.");
    note_status(s.help_text(), extra.empty() ? nullptr : extra.c_str());
    ImGui::EndDisabled();
    if (hosts) {  // beside it too: a controller cannot move to a disabled entry, to read its help
        ImGui::SameLine();
        ImGui::TextDisabled("(the host's)");
    } else if (!own_enabled && hosts_value(s) && s.disabled_why()) {
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", s.disabled_why());
    } else if (!s.is_default()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Reset")) s.reset();
        note_status("Back to the default.");
    }
    ImGui::PopID();
}

// A yes/no question's text and buttons, in the window just begun. Yes gets the focus when `focus`
// is set, so A and Enter answer yes. True once it is answered: No, B and Esc leave `yes` false.
static bool question_body(const char* text, bool focus, bool& yes) {
    // A long question takes more lines, not a box wider than the window.
    const float wrap = std::min(ImGui::GetFontSize() * 46.0f, ImGui::GetIO().DisplaySize.x * 0.8f);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    yes = ImGui::Button("Yes");
    if (focus) ImGui::SetKeyboardFocusHere(-1);
    ImGui::SameLine();
    const bool no = ImGui::Button("No") || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight) ||
                    ImGui::IsKeyPressed(ImGuiKey_Escape);
    return yes || no;
}

static void draw_button(const menu::Button& b) {
    ImGui::PushID(b.label);
    if (ImGui::Button(b.label)) {
        if (b.confirm || b.confirm_now) ImGui::OpenPopup("##confirm");
        else b.fn();
    }
    // GCN_MENU_ASK=<label>: a test opens that button's question, for a picture.
    static const char* ask = getenv("GCN_MENU_ASK");
    if (ask && !strcmp(ask, b.label)) {
        ImGui::OpenPopup("##confirm");
        ask = nullptr;
    }
    note_status(b.help);
    if (ImGui::BeginPopupModal("##confirm", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        bool yes;
        if (question_body(b.confirm_now ? b.confirm_now() : b.confirm, ImGui::IsWindowAppearing(), yes)) ImGui::CloseCurrentPopup();
        if (yes) b.fn();
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

static void draw_section(const Section& sec, float scale) {
    // Buttons side by side; everything else on its own line.
    bool after_button = false;
    for (const Entry& e : sec) {
        if (e.button) {
            if (after_button) ImGui::SameLine();
            draw_button(*e.button);
            after_button = true;
            continue;
        }
        after_button = false;
        if (e.setting) draw_setting(*e.setting, scale);
        else if (e.note) {
            if (const char* text = e.note->live ? e.note->live() : e.note->text) ImGui::TextWrapped("%s", text);
        }
        else if (e.draw) e.draw->fn();
    }
}

// A game's question (menu::ask), in the menu's place: Yes has the focus, so A answers yes;
// No, B, Esc, Start and Back close it.
static void draw_question() {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.94f);
    if (g_focus) ImGui::SetNextWindowFocus();
    ImGui::Begin("##question", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings);
    bool yes;
    if (question_body(g_question.text, g_focus, yes)) {
        void (*fn)() = g_question.yes;
        close();
        if (yes && fn) fn();
    }
    ImGui::TextDisabled("A: yes   B: no");
    ImGui::End();
    g_focus = false;
}

// A question that a menu page asked while it was drawn just now (menu::ask), over the menu, which
// is there again after the answer. Returns what to run, once the answer is yes.
static void (*draw_page_question())() {
    menu::Question q;
    if (menu::take_question(q)) {
        g_question = q;
        g_page_asking = true;
        ImGui::OpenPopup("##page_question");
    }
    if (!g_page_asking) return nullptr;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    bool yes = false, answered = true;
    if (ImGui::BeginPopupModal("##page_question", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_NoMove)) {
        answered = question_body(g_question.text, ImGui::IsWindowAppearing(), yes);
        if (answered) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (answered) g_page_asking = false;
    return yes ? g_question.yes : nullptr;
}

// A game's hint (menu::hint), at the bottom right while the menu is closed.
static void draw_game_hint(const char* text) {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float pad = ImGui::GetStyle().WindowPadding.x;
    ImGui::SetNextWindowPos(ImVec2(ds.x - pad, ds.y - pad), ImGuiCond_Always, ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##game_hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(text);
    ImGui::End();
}

static const char* default_status() {
    return captures_input() ? "F1, Esc or the controller's Back closes the menu." : "F1 or Esc closes the menu.";
}

// The height of the help line under the pages: enough for the longest text any entry of the
// tree can put there at `wrap` wide, so that the layout stays still as the cursor moves.
static float status_height(const std::map<std::string, Menu>& tree, float wrap) {
    float h = 0.0f;
    auto fit = [&](const std::string& text) { h = std::max(h, ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap).y); };
    fit(default_status());
    fit("Back to the default.");
    for (const auto& [m, menu] : tree)
        for (const auto& [p, page] : menu)
            for (const auto& [s, section] : page)
                for (const Entry& e : section) {
                    if (e.button && e.button->help) fit(e.button->help);
                    if (!e.setting) continue;
                    // The longest it can be: the help and every note draw_setting may add to it.
                    std::string text = e.setting->help_text() ? e.setting->help_text() : "";
                    auto add = [&](const char* more) { text += (text.empty() ? "" : " ") + std::string(more); };
                    if (hosts_value(*e.setting)) add(kHostsValue);
                    if (e.setting->disabled_why()) add(e.setting->disabled_why());
                    if (e.setting->flag_bits() & settings::Restart) add("Takes effect after a restart.");
                    if (e.setting->overridden()) add("Set from the command line for this run.");
                    fit(text);
                }
    return h;
}

static void draw_menu(float scale) {
    if (g_asking) {
        draw_question();
        return;
    }
    const auto tree = build_tree();
    const auto order = menu_order(tree);
    if (std::find(order.begin(), order.end(), g_menu) == order.end()) g_menu = order.empty() ? "" : order[0];
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(ds.x * 0.92f, 720.0f * scale), std::min(ds.y * 0.88f, 460.0f * scale)),
                             ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.94f);
    if (g_focus) ImGui::SetNextWindowFocus();
    // The window itself never scrolls: its parts have fixed sizes, and the pages and the help
    // line scroll on their own.
    ImGui::Begin(GCN_APP_LABEL "###menu", nullptr,
                 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);
    g_status.clear();
    // The help line's height comes from every text it can show, not from the one shown now
    // (a long one used to push the window into scrolling, and the pages with it). It takes
    // at least two lines and at most 40% of the window; past that it scrolls.
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float line = ImGui::GetTextLineHeight();
    const float status_lo = line * 2.0f + style.ItemSpacing.y;
    const float status_h = std::clamp(status_height(tree, avail.x), status_lo, std::max(status_lo, avail.y * 0.4f));
    // Under the pages: the item spacing, the separator and its spacing, then the help line.
    const float footer = status_h + style.ItemSpacing.y * 2.0f + 1.0f;
    ImGui::BeginChild("##menus", ImVec2(130.0f * scale, -footer), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
    for (const std::string& m : order) {
        const bool sel = m == g_menu;
        if (ImGui::Selectable(m.c_str(), sel)) g_menu = m;
        // Moving through the list with the d-pad or the keys shows each menu as it goes.
        if (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible && !sel) g_menu = m;
        if (g_focus && sel) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##page", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
    // GCN_MENU_SCROLL=<pixels>, with GCN_MENU_SHOT: the page is scrolled that far (as far as it
    // goes), so a picture can show what is below the top of a long page.
    if (!g_shot_dir.empty()) {
        static const char* e = getenv("GCN_MENU_SCROLL");
        if (e && *e) ImGui::SetScrollY((float)atof(e));
    }
    if (const auto it = tree.find(g_menu); it != tree.end()) {
        std::vector<std::string> pages;
        for (const auto& [p, page] : it->second) pages.push_back(p);
        menu::sort_children(g_menu, pages);
        for (const std::string& p : pages) {
            if (!p.empty()) ImGui::SeparatorText(p.c_str());
            const Page& page = it->second.at(p);
            std::vector<std::string> secs;
            for (const auto& [s, sec] : page) secs.push_back(s);
            menu::sort_children(g_menu + "/" + p, secs);
            for (const std::string& s : secs) {
                if (!s.empty()) ImGui::TextDisabled("%s", s.c_str());
                draw_section(page.at(s), scale);
            }
            ImGui::Spacing();
        }
    }
    ImGui::EndChild();
    ImGui::Separator();
    if (g_status.empty()) g_status = default_status();
    // Its scroll goes back to the top when the text changes.
    static std::string shown;
    const bool changed = shown != g_status;
    shown = g_status;
    ImGui::BeginChild("##status", ImVec2(0, status_h), ImGuiChildFlags_None, ImGuiWindowFlags_NoNav);
    if (changed) ImGui::SetScrollY(0.0f);
    ImGui::TextWrapped("%s", g_status.c_str());
    ImGui::EndChild();
    void (*yes)() = draw_page_question();
    ImGui::End();
    g_focus = false;
    if (yes) yes();
}

static void draw_hint() {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float pad = ImGui::GetStyle().WindowPadding.x;
    ImGui::SetNextWindowPos(ImVec2(pad, ds.y - pad), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("Menu: F1, Esc, or the controller's Back button");
    ImGui::End();
}

// ---- drawing ----

static bool hint_showing() { return s_show_hint && !g_open && g_start_ms && SDL_GetTicks() - g_start_ms < 6000; }

// "Update available" (update.h): once per run, where the hint was, once the hint is gone.
static std::string g_notice;
static uint32_t g_notice_until;
static void take_notice() {
    if (g_open || hint_showing() || !g_start_ms || !update::take_notice()) return;
    g_notice = "Update available: " + update::status().remote + ". Menu (F1) > Help > Update";
    g_notice_until = SDL_GetTicks() + 12000;
    if (getenv("GCN_UPDATE_LOG")) {
        fprintf(stderr, "[update] note shown: %s\n", g_notice.c_str());
        fflush(stderr);
    }
}
static bool notice_showing() { return !g_open && !g_notice.empty() && (int32_t)(g_notice_until - SDL_GetTicks()) > 0; }
static void draw_notice() {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float pad = ImGui::GetStyle().WindowPadding.x;
    ImGui::SetNextWindowPos(ImVec2(pad, ds.y - pad), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.75f);
    ImGui::Begin("##update_notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(g_notice.c_str());
    ImGui::End();
}

static std::string g_toast;
static uint32_t g_toast_until;
void toast(const char* text, uint32_t ms) {
    g_toast = text;
    g_toast_until = SDL_GetTicks() + ms;
}
static bool toast_showing() { return !g_toast.empty() && (int32_t)(g_toast_until - SDL_GetTicks()) > 0; }

// Netplay's line at the bottom of the screen: who paused, the ping and the delay (netplay.h).
static std::string g_netplay_banner;
static bool netplay_banner_showing() {
    g_netplay_banner = netplay::banner(g_open);
    return !g_netplay_banner.empty();
}
static void draw_netplay_banner() {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float pad = ImGui::GetStyle().WindowPadding.y;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y - pad * 2), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.8f);
    ImGui::Begin("##netplay", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(g_netplay_banner.c_str());
    ImGui::End();
}
static void draw_toast() {
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float pad = ImGui::GetStyle().WindowPadding.y;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, pad * 2), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.7f);
    ImGui::Begin("##toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(g_toast.c_str());
    ImGui::End();
}

// The frame in framebuffer 0, kept for redraw().
static void capture_frozen(int w, int h) {
    if (!g_frozen_fbo || w != g_frozen_w || h != g_frozen_h) {
        if (!g_frozen_fbo) {
            glGenFramebuffers(1, &g_frozen_fbo);
            glGenTextures(1, &g_frozen_tex);
        }
        glBindTexture(GL_TEXTURE_2D, g_frozen_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, g_frozen_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_frozen_tex, 0);
        g_frozen_w = w;
        g_frozen_h = h;
    }
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, present::framebuffer());
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_frozen_fbo);
    glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
    if (scissor) glEnable(GL_SCISSOR_TEST);
    g_have_frozen = true;
}

// The kept frame into `fbo`, at the window's size now.
static void show_frozen(GLuint fbo, int w, int h) {
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    if (g_have_frozen) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, g_frozen_fbo);
        glBlitFramebuffer(0, 0, g_frozen_w, g_frozen_h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    } else {
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

// GCN_MENU_SHOT: once the game is paused under the menu, a picture of each top menu.
static void shot_step(int w, int h) {
    if (g_shot_dir.empty() || !g_open || g_quit) return;
    if (s_pause && !guest_paused()) return;
    if (++g_shot_wait < 10) return;  // a few frames for the layout to settle
    g_shot_wait = 0;
    static GLuint fbo, tex;
    static int fw, fh;
    if (!fbo || fw != w || fh != h) {
        if (!fbo) {
            glGenFramebuffers(1, &fbo);
            glGenTextures(1, &tex);
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
        fw = w;
        fh = h;
    }
    show_frozen(fbo, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    std::vector<uint8_t> px((size_t)w * h * 4), flip(px.size());
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
    const size_t stride = (size_t)w * 4;
    for (int y = 0; y < h; y++) memcpy(&flip[(size_t)y * stride], &px[(size_t)(h - 1 - y) * stride], stride);
    for (size_t i = 3; i < flip.size(); i += 4) flip[i] = 255;
    char path[1024];
    snprintf(path, sizeof path, "%s/menu_%d_%s.png", g_shot_dir.c_str(), g_shot_index, g_menu.c_str());
    write_png(path, flip.data(), w, h);
    fprintf(stderr, "[menu] %s written\n", path);
    const auto order = menu_order(build_tree());
    const auto it = std::find(order.begin(), order.end(), g_menu);
    g_shot_index++;
    if (it == order.end() || it + 1 == order.end()) g_quit = true;
    else g_menu = *(it + 1);
}

// Labels a game places over its picture (menu::labels), gathered each frame drawn.
static std::vector<menu::Label> g_labels;
static bool labels_showing() {
    g_labels.clear();
    if (g_open) return false;
    for (auto fn : menu::label_sources()) fn(g_labels);
    return !g_labels.empty();
}
static ImU32 im_color(uint32_t argb) {
    return IM_COL32((argb >> 16) & 255, (argb >> 8) & 255, argb & 255, argb >> 24);
}
// Behind every window, so that the menu's hints and toasts stay on top. Placed on the
// picture as gx::render_shown_picture says a centred 2D draw is; the text's height follows
// the picture's, so a label keeps its size against what the game drew at any window size.
static void draw_labels() {
    const gx::ShownPicture s = gx::render_shown_picture();
    if (s.w <= 0 || s.h <= 0 || s.guest_w <= 0 || s.guest_h <= 0) return;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float k = (float)s.h / (float)s.guest_h;  // window pixels per guest line
    for (const menu::Label& l : g_labels) {
        const float cx = l.pin == menu::Label::LeftEdge    ? (float)s.x + l.x * k
                         : l.pin == menu::Label::RightEdge ? (float)(s.x + s.w) - l.x * k
                                                           : (float)s.x + (float)s.w * (0.5f + (l.x / (float)s.guest_w - 0.5f) * s.narrow);
        const float cy = (float)s.y + l.y * k;
        const float size = std::max(1.0f, l.size * k);
        const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0.0f, l.text.c_str());
        const float px = size * 0.4f, py = size * 0.12f, round = size * 0.2f;
        const ImVec2 a(std::floor(cx - t.x * 0.5f - px), std::floor(cy - t.y * 0.5f - py));
        const ImVec2 b(std::ceil(cx + t.x * 0.5f + px), std::ceil(cy + t.y * 0.5f + py));
        if (l.back >> 24) dl->AddRectFilled(a, b, im_color(l.back), round);
        if (l.edge >> 24) dl->AddRect(a, b, im_color(l.edge), round, 0, std::max(1.0f, size * 0.08f));
        dl->AddText(font, size, ImVec2(std::round(cx - t.x * 0.5f), std::round(cy - t.y * 0.5f)), im_color(l.color),
                    l.text.c_str());
    }
}

// GCN_DUMP_WINDOW=1: beside each frame dump (--dump-dir), the window as it shows that frame,
// with the overlay over it (the labels, hints and toasts), as window_<n>.png. The frame dumps
// are taken before the overlay is drawn.
static void write_window(const char* path, int w, int h);
static void dump_window(int w, int h) {
    static const bool on = [] { const char* v = getenv("GCN_DUMP_WINDOW"); return v && atoi(v); }();
    if (!on || !gx::g_dump_dir || !gx::render_last_dumped() || w <= 0 || h <= 0) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/window_%05u.png", gx::g_dump_dir, gx::present_count());
    write_window(path, w, h);
}
static void write_window(const char* path, int w, int h) {
    std::vector<uint8_t> px((size_t)w * h * 4), flip(px.size());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, present::framebuffer());
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const size_t stride = (size_t)w * 4;
    for (int y = 0; y < h; y++) memcpy(&flip[(size_t)y * stride], &px[(size_t)(h - 1 - y) * stride], stride);
    for (size_t i = 3; i < flip.size(); i += 4) flip[i] = 255;
    write_png(path, flip.data(), w, h);
}

// One ImGui frame into the window's framebuffer, if anything is to be shown.
static void render(int w, int h) {
    const char* game_hint = nullptr;
    if (!g_open)
        for (auto text : menu::hints())
            if ((game_hint = text())) break;
    const bool banner = netplay_banner_showing();
    const bool labels = labels_showing();
    const bool perf_on = perf::showing();
    if (!g_open && !hint_showing() && !game_hint && !toast_showing() && !notice_showing() && !banner && !labels &&
        !perf_on)
        return;
    // The backend makes its GL objects in its first NewFrame; the font atlas is rebuilt
    // after that, so there is one texture for it.
    ImGui_ImplOpenGL3_NewFrame();
    const float scale = effective_scale(h);
    if (scale != g_font_scale) build_style(scale);
    ImGuiIO& io = ImGui::GetIO();
    if (captures_input()) io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    else io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    // A hint or a toast over the game must not show the pointer: it is sync_cursor's then.
    if (g_open) io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    else io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    if (labels) draw_labels();
    if (g_open) draw_menu(scale);
    else {
        if (hint_showing()) draw_hint();
        else if (notice_showing()) draw_notice();
        if (game_hint) draw_game_hint(game_hint);
    }
    if (toast_showing()) draw_toast();
    if (banner) draw_netplay_banner();
    if (perf_on) perf::draw(scale);
    ImGui::Render();
    glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    shot_step(w, h);
}

void draw_screen(int w, int h, void (*draw)()) {
    if (!g_ready || w <= 0 || h <= 0) return;
    if (g_have_frozen) show_frozen(present::framebuffer(), w, h);
    else {
        glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.04f, 0.05f, 0.09f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    ImGui_ImplOpenGL3_NewFrame();
    const float scale = effective_scale(h);
    if (scale != g_font_scale) build_style(scale);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    draw();
    ImGui::Render();
    glBindFramebuffer(GL_FRAMEBUFFER, present::framebuffer());
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    // GCN_NETPLAY_SHOT=<dir>: a picture of it every half second, for a test.
    static const char* dir = getenv("GCN_NETPLAY_SHOT");
    static uint32_t last = 0;
    static int n = 0;
    if (dir && *dir && SDL_GetTicks() - last > 500 && n < 60) {
        last = SDL_GetTicks();
        plat_make_dirs(dir);
        write_window((std::string(dir) + "/screen_" + std::to_string(100 + n++) + ".png").c_str(), w, h);
    }
}

// Saving: when the menu closes, at exit, and two seconds after a change while it's open.
static void autosave() {
    if (g_no_save) return;
    if (!settings::dirty()) { g_dirty_since = 0; return; }
    const uint32_t now = SDL_GetTicks() | 1;
    if (!g_dirty_since) g_dirty_since = now;
    else if (now - g_dirty_since >= 2000) { settings::save(); g_dirty_since = 0; }
}

// The mouse pointer while the menu is closed: hidden in fullscreen, so it does not sit over the
// game; shown in a window. While the menu is open, ImGui shows it and picks its shape (render).
// Relative mouse mode (input_ports) hides it on its own.
static int g_cursor = -1;  // what sync_cursor last set; -1 after the menu had it
static void sync_cursor() {
    if (g_open) { g_cursor = -1; return; }
    const bool full = g_win && (SDL_GetWindowFlags(g_win) & SDL_WINDOW_FULLSCREEN);
    const int want = full ? SDL_DISABLE : SDL_ENABLE;
    if (want == g_cursor) return;
    g_cursor = want;
    SDL_ShowCursor(want);
}

static void frame_common() {
    if (!g_start_ms) g_start_ms = SDL_GetTicks() | 1;
    if (g_open_at >= 0 && gx::present_count() >= (uint32_t)g_open_at) {
        g_open_at = -1;
        open(g_open_menu.empty() ? nullptr : g_open_menu.c_str());
    }
    pages_frame();
    take_notice();
    // A question from the game. With the menu open it is dropped: the game's pad filters run
    // before the menu takes the pad, so it can come from a press meant for the menu. A page's own
    // question never gets here: draw_menu takes it in the frame that asks it.
    menu::Question q;
    if (menu::take_question(q) && !g_open) {
        g_question = q;
        g_asking = true;
        open();
    }
    sync_pause();
    sync_cursor();
    autosave();
}

void draw(int w, int h) {
    if (!g_ready) return;
    frame_common();
    // In netplay every frame is kept: the other player's pause holds the game here without
    // the menu, and the frame is shown again under the banner.
    if (g_open || netplay::active()) capture_frozen(w, h);
    perf::frame();
    const auto t0 = std::chrono::steady_clock::now();
    render(w, h);
    // What the overlay costs a frame, when it is the only thing drawn (the Full view shows it).
    if (!g_open && perf::showing())
        perf::note_cost(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    dump_window(w, h);
    g_last_redraw = SDL_GetTicks();
}

bool redraw(int w, int h) {
    // In netplay the pause can end with the menu closed (the other player's), and no frame
    // comes while it holds the game: frame_common() below must still run to end it.
    if (!g_ready || (!g_open && !netplay::active())) return false;
    // A paused game sends no frames; about 60 a second is plenty for the menu.
    const uint32_t now = SDL_GetTicks();
    if (now - g_last_redraw < 16) return false;
    g_last_redraw = now;
    frame_common();
    // Not while the game runs: a frame shown again between the game's own would judder.
    if (!g_open && !netplay::holding()) return false;
    show_frozen(present::framebuffer(), w, h);
    render(w, h);
    return true;
}

}  // namespace overlay
