// The menu's generic pages: what the runtime itself does (the game, the window, the
// renderer, the sound). A game's own entries come from its SOURCES. See overlay.h.
#include "overlay.h"
#include "menu.h"
#include "netplay.h"
#include "report.h"
#include "settings.h"
#include "update.h"
#include "hw/ax.h"
#include "gx/gl.h"
#include "gx/render_gl.h"
#include <SDL.h>
#include "imgui.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>

void audio_set_volume(float v);
void audio_set_leveling(bool on);

namespace overlay {

// ---- Game ----
static void resume() { close(); }
static void reset() { reset_console(); }
static void quit() { request_quit(); }

// In a netplay session both end the match, and there is no progress to lose: it plays on a card of its own.
static const char* reset_question() {
    return netplay::active() ? "Reset the console? This ends the match for both players." : "Reset the console? Anything not saved in the game is lost.";
}
static const char* quit_question() {
    return netplay::active() ? "Quit the game? This ends the match for both players." : "Quit the game? Anything not saved in the game is lost.";
}

static const bool s_entries = [] {
    menu::button("Game", "Resume", resume, "Back to the game.");
    menu::button("Game", "Reset", reset, "Starts the console again, as its reset button would.",
                 reset_question);
    menu::button("Game", "Quit", quit, "Closes the game.", quit_question);
    menu::layout("Graphics", {"Display", "Rendering", "Upscaling"});
    menu::layout("Help", {"Update", "About", "Report a problem", "Keys", "Files"});
    return true;
}();

// ---- Graphics ----
static void apply_fullscreen(bool on) {
    if (SDL_Window* w = window()) {
        const bool full = SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        if (full != on) SDL_SetWindowFullscreen(w, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    }
}
static auto& s_fullscreen = settings::toggle("graphics.fullscreen", "Graphics/Display", "Fullscreen")
                                .help("Borderless fullscreen on the window's display. F11 or Alt+Enter switches it too.")
                                .on_change(apply_fullscreen);

// The internal resolution: the window's own (render_set_match_output), or a multiple of the
// console's. Either can change while the game runs.
static void apply_scale();
static auto& s_match_window =
    settings::toggle("graphics.match_window", "Graphics/Rendering", "Match window")
        .help("Draws the game at the window's own resolution, or the screen's in fullscreen, and follows the "
              "window as it changes. --scale=window sets it for one run.")
        .on_change([](bool) { apply_scale(); });
static bool scale_free() { return !s_match_window.get(); }
static auto& s_internal_scale =
    settings::slider("graphics.internal_scale", "Graphics/Rendering", "Internal resolution", 2.0f, 1.0f, 8.0f)
        .step(0.25)
        .format("%.4gx native")
        .help("How many times the console's own resolution the game is drawn at: higher is sharper, and "
              "slower. --scale sets it for one run, to any fraction (--scale=2.3).")
        .enabled_if(scale_free, "Match window sets it.")
        .on_change([](float) { apply_scale(); });
static void apply_scale() {
    gx::render_set_match_output(s_match_window.get());
    if (!s_match_window.get()) gx::render_set_internal_scale(s_internal_scale.get());
}
// Upscaling (render_set_upscaler): how a picture drawn smaller than the window is brought up
// to it. Off is the bilinear blit the renderer always used. Host-only, like the aspect: the
// guest never sees it.
static void apply_upscaling();
static auto& s_upscaling =
    settings::choice("graphics.upscaling", "Graphics/Upscaling", "Upscaling", {"Off", "FSR 1"}, 0)
        .help("How the picture is brought up to the window when it is drawn smaller than the window. Off: "
              "smooth (bilinear) scaling, as before. FSR 1: AMD FidelityFX Super Resolution 1, which keeps "
              "edges sharp. It does nothing when the picture is drawn at or above the window's size: lower "
              "the internal resolution, or pick a render resolution below.")
        .on_change([](int) { apply_upscaling(); });
static bool fsr_on() { return s_upscaling.get() == 1; }
static bool fsr_render_free() { return fsr_on() && s_match_window.get(); }
static auto& s_fsr_sharpness =
    settings::slider("graphics.fsr_sharpness", "Graphics/Upscaling", "FSR sharpness", 0.2f, 0.0f, 2.0f)
        .step(0.05)
        .format("%.2f stops")
        .help("How much FSR 1 sharpens (RCAS). 0 is the most; each stop halves it, so 2 is a quarter. AMD "
              "recommends 0.2.")
        .enabled_if(fsr_on, "Upscaling is off.")
        .on_change([](float v) { gx::render_set_sharpness(v); });
// AMD's FSR 1 quality modes: the window's size divided by 1.3, 1.5, 1.7 and 2 in each axis.
static const float kRenderFractions[] = {1.0f, 1.0f / 1.3f, 1.0f / 1.5f, 1.0f / 1.7f, 0.5f};
static auto& s_fsr_render =
    settings::choice("graphics.fsr_render", "Graphics/Upscaling", "Render resolution",
                     {"Window", "Ultra quality", "Quality", "Balanced", "Performance"}, 0)
        .help("With Match window, draws the game below the window's resolution, and FSR 1 brings it up to the "
              "window: Ultra quality 77%, Quality 67%, Balanced 59%, Performance 50% of the window in each "
              "direction. Lower is faster and softer. Window draws at the window's own size, where FSR 1 has "
              "nothing to do. Without Match window, the internal resolution sets the size instead.")
        .enabled_if(fsr_render_free, "Needs Upscaling at FSR 1 and Match window on.")
        .on_change([](int) { apply_upscaling(); });
static void apply_upscaling() {
    gx::render_set_upscaler(s_upscaling.get());
    gx::render_set_sharpness(s_fsr_sharpness.get());
    gx::render_set_match_fraction(fsr_on() ? kRenderFractions[s_fsr_render.get()] : 1.0f);
}
static void draw_upscaling_note() {
    if (!fsr_on()) return;
    int iw, ih, ow, oh;
    if (gx::render_upscaled(&iw, &ih, &ow, &oh))
        ImGui::TextDisabled("FSR 1 brings %dx%d up to %dx%d.", iw, ih, ow, oh);
    else
        ImGui::TextDisabled("FSR 1 is idle: the picture is drawn at or above the window's size.");
}

static void draw_scale_note() {
    int w = 0, h = 0;
    gx::render_picture_size(&w, &h);
    if (w > 0 && h > 0)
        ImGui::TextDisabled("Drawn at %dx%d (%.4gx).", w, h, gx::render_internal_scale());
}

// The renderer widens the picture itself (render_set_aspect), so this is the host's alone:
// the guest never sees it, and it can change while the game runs.
static const float kAspects[] = {4.0f / 3.0f, 16.0f / 9.0f, 16.0f / 10.0f, 21.0f / 9.0f};
static auto& s_aspect =
    settings::choice("graphics.aspect", "Graphics/Display", "Aspect ratio", {"4:3", "16:9", "16:10", "21:9"}, 0)
        .help("The shape of the picture. A wider one shows more of the scene at the sides. --aspect sets it for "
              "one run, to any ratio.")
        .on_change([](int v) { gx::render_set_aspect(kAspects[v]); });
static bool g_custom_aspect;  // --aspect gave a ratio none of the choices is

static void draw_aspect_note() {
    if (g_custom_aspect && std::fabs(gx::render_aspect() - kAspects[s_aspect.get()]) > 0.01f)
        ImGui::TextDisabled("Shown at %.2f:1 for this run (--aspect).", gx::render_aspect());
}

// ---- Audio ----
static auto& s_volume = settings::slider("audio.master_volume", "Audio/Volume", "Master volume", 100, 0, 100)
                            .format("%d%%")
                            .help("Everything the game plays.")
                            .on_change([](int v) { audio_set_volume(v / 100.0f); });
// A volume per group, for a game that sorts its voices (hw/ax.h): what the device plays only.
static bool has_groups() { return ax_has_voice_classifier(); }
static auto& s_music = settings::slider("audio.music_volume", "Audio/Volume", "Music", 100, 0, 100)
                           .format("%d%%")
                           .help("The music, under the master volume.")
                           .visible_if(has_groups)
                           .on_change([](int v) { audio_set_group_volume(kGroupMusic, v / 100.0f); });
static auto& s_effects = settings::slider("audio.effects_volume", "Audio/Volume", "Effects", 100, 0, 100)
                             .format("%d%%")
                             .help("Sound effects, under the master volume.")
                             .visible_if(has_groups)
                             .on_change([](int v) { audio_set_group_volume(kGroupEffects, v / 100.0f); });
static auto& s_voices = settings::slider("audio.voice_volume", "Audio/Volume", "Voices", 100, 0, 100)
                            .format("%d%%")
                            .help("Speech, under the master volume.")
                            .visible_if(has_groups)
                            .on_change([](int v) { audio_set_group_volume(kGroupVoices, v / 100.0f); });
static auto& s_leveling = settings::toggle("audio.leveling", "Audio/Volume", "Even out loudness")
                              .help("Makes loud parts quieter and keeps every peak under the top of the scale, so "
                                    "quiet speech and loud music are closer in level and nothing clips. Off plays "
                                    "the game's own levels.")
                              .on_change([](bool on) { audio_set_leveling(on); });

// ---- Help ----
static void draw_about() {
    ImGui::TextUnformatted(GCN_APP_LABEL);
    ImGui::TextDisabled("OpenGL: %s", (const char*)glGetString(GL_RENDERER));
    ImGui::TextDisabled("        %s", (const char*)glGetString(GL_VERSION));
    ImGui::TextDisabled("Dear ImGui %s", IMGUI_VERSION);
}
static void draw_keys() {
    ImGui::BulletText("F1, or Esc: open and close this menu");
    ImGui::BulletText("A controller's Back (View, Select, Share, -): the same");
    ImGui::BulletText("Hold L + R + Start for a second: open it, on a controller without Back");
    ImGui::BulletText("D-pad or arrow keys to move, A or Enter to choose, B to cancel");
    ImGui::BulletText("F11 or Alt+Enter: fullscreen");
}
static void draw_files() {
    ImGui::TextWrapped("Settings: %s, in the game's folder. Only what you change is written there.",
                       settings::file_path().c_str());
    ImGui::TextWrapped("Controller bindings: controls.txt. The memory card and logs: saves/.");
}
// A bug report the player reads here, then takes to GitHub or the clipboard (report.h).
// GCN_REPORT=1 prints it and its link once, for a test without a browser.
static void draw_report() {
    static report::Report r;
    static uint32_t built, copied;
    static bool failed;
    const uint32_t now = SDL_GetTicks() | 1;
    if (!built || now - built > 1000) {
        const bool first = !built;
        built = now;
        r = report::build((const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION));
        if (first && getenv("GCN_REPORT")) {
            fprintf(stderr, "[report] text:\n%s\n[report] link (%zu characters): %s\n", r.text.c_str(), r.url.size(),
                    r.url.c_str());
            fflush(stderr);
        }
    }
    if (!r.url.empty()) {
        ImGui::TextWrapped("Open on GitHub opens the bug report form in your browser, filled in with the text below. "
                           "Nothing is sent until you press Submit there.");
        if (ImGui::Button("Open on GitHub")) failed = SDL_OpenURL(r.url.c_str()) != 0;
        ImGui::SameLine();
    }
    if (ImGui::Button("Copy system info")) copied = SDL_SetClipboardText(r.text.c_str()) == 0 ? now : 0;
    if (copied && now - copied < 3000) {
        ImGui::SameLine();
        ImGui::TextDisabled("Copied.");
    }
    if (failed) ImGui::TextWrapped("The browser did not open. Use Copy system info, and paste it into the form.");
    if (r.shortened) ImGui::TextWrapped("The form gets a shorter list of settings. Copy system info has all of it.");
    ImGui::BeginChild("##report", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 10), ImGuiChildFlags_Borders);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(r.text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
}
// Help > Update (update.h): what the check found, and Update now, which asks first.
// GCN_UPDATE_PRESS=confirm presses Update now when it is offered; =yes also answers yes.
static bool update_page_shown() {
    return update::status().state != update::State::Off || !update::config().off_reason.empty();
}
static void draw_update() {
    const update::Status st = update::status();
    const update::Config& c = update::config();
    static std::string error;
    switch (st.state) {
    case update::State::Off:
        ImGui::TextWrapped("%s", c.off_reason.c_str());
        return;
    case update::State::Idle:
        ImGui::TextWrapped("You have %s. The check at startup is off (Game > Menu).", st.local.c_str());
        break;
    case update::State::Checking: ImGui::TextWrapped("Looking for a newer release..."); return;
    case update::State::Failed:
        ImGui::TextWrapped("You have %s. The check did not get an answer (no connection?).", st.local.c_str());
        break;
    case update::State::Current: ImGui::TextWrapped("You have the newest release, %s.", st.local.c_str()); break;
    case update::State::Newer: break;
    }
    if (st.state != update::State::Newer) {
        if (ImGui::Button("Check now")) update::check_now();
        return;
    }
    update::take_notice();  // seen here: no note over the game after this
    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Update available: %s", st.remote.c_str());
    ImGui::TextDisabled("You have %s.", st.local.c_str());
    if (!st.notes.empty()) {
        // As high as its lines (a long one wraps to more), up to six.
        const int lines = 1 + (int)std::count(st.notes.begin(), st.notes.end(), '\n');
        const float rows = std::min(6.0f, (float)lines) + 0.6f;
        ImGui::BeginChild("##notes", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * rows), ImGuiChildFlags_Borders);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(st.notes.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
    }
    if (!c.install) {
        if (!c.no_install_reason.empty()) ImGui::TextWrapped("%s", c.no_install_reason.c_str());
        if (!c.release_page.empty() && ImGui::Button("Open the release page")) SDL_OpenURL(c.release_page.c_str());
        return;
    }
    static int pressed = -1;  // GCN_UPDATE_PRESS: frames since the question opened
    const char* press = getenv("GCN_UPDATE_PRESS");
    bool open_question = ImGui::Button("Update now");
    if (press && pressed < 0) {
        open_question = true;
        pressed = 0;
    }
    if (open_question) {
        error.clear();
        ImGui::OpenPopup("##update_confirm");
    }
    if (ImGui::BeginPopupModal("##update_confirm", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextUnformatted(c.confirm.c_str());
        ImGui::Spacing();
        bool yes = ImGui::Button("Yes");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere(-1);
        if (press && !strcmp(press, "yes") && pressed >= 0 && ++pressed == 30) yes = true;
        ImGui::SameLine();
        const bool no = ImGui::Button("No") || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight) ||
                        ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (yes) {
            ImGui::CloseCurrentPopup();
            SDL_Window* w = window();
            const bool show = !w || !(SDL_GetWindowFlags(w) & SDL_WINDOW_HIDDEN);
            if (getenv("GCN_UPDATE_LOG")) {
                fprintf(stderr, "[update] Update now: yes\n");
                fflush(stderr);
            }
            if (c.install(show, error)) menu::quit();
            else if (error.empty()) error = "The update did not start.";
        } else if (no) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (!error.empty()) ImGui::TextWrapped("%s", error.c_str());
}

static const bool s_help = [] {
    add_draw("Graphics/Display", draw_aspect_note);
    add_draw("Graphics/Rendering", draw_scale_note);
    add_draw("Graphics/Upscaling", draw_upscaling_note);
    add_draw("Help/Update", draw_update, update_page_shown);
    add_draw("Help/About", draw_about);
    add_draw("Help/Report a problem", draw_report);
    add_draw("Help/Keys", draw_keys);
    add_draw("Help/Files", draw_files);
    return true;
}();

void pages_startup(float& scale, bool& match_window, bool& fullscreen, bool aspect_given) {
    if (match_window) {
        settings::set_override("graphics.match_window", "on");
    } else if (scale > 0.0f) {
        char text[32];
        snprintf(text, sizeof text, "%g", scale);
        settings::set_override("graphics.internal_scale", text);
        if (s_match_window.get()) settings::set_override("graphics.match_window", "off");
    }
    if (!(scale > 0.0f)) scale = s_internal_scale.get();
    match_window = s_match_window.get();
    gx::render_set_match_output(match_window);
    if (fullscreen) settings::set_override("graphics.fullscreen", "on");
    else fullscreen = s_fullscreen.get();
    if (aspect_given) {
        // The command line's ratio stands; the setting follows it when it is one of the choices.
        const float a = gx::render_aspect();
        g_custom_aspect = true;
        for (int i = 0; i < (int)(sizeof kAspects / sizeof kAspects[0]); i++)
            if (std::fabs(a - kAspects[i]) < 0.01f) {
                settings::set_override("graphics.aspect", s_aspect.text_of(i).c_str());
                g_custom_aspect = false;
            }
    } else {
        gx::render_set_aspect(kAspects[s_aspect.get()]);
    }
    audio_set_volume(s_volume.get() / 100.0f);
    audio_set_group_volume(kGroupMusic, s_music.get() / 100.0f);
    audio_set_group_volume(kGroupEffects, s_effects.get() / 100.0f);
    audio_set_group_volume(kGroupVoices, s_voices.get() / 100.0f);
    audio_set_leveling(s_leveling.get());
    apply_upscaling();
}

void pages_frame() {
    // F11 and Alt+Enter switch the window themselves; the setting follows, so it's kept.
    if (SDL_Window* w = window()) {
        const bool full = SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        if (full != s_fullscreen.get()) s_fullscreen.set(full);
    }
}

}  // namespace overlay
