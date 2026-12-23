// Netplay from the menu: netplay_screens.h.
#include "netplay_screens.h"

#include "input_log.h"
#include "menu.h"
#include "netplay.h"
#include "overlay.h"
#include "platform.h"

#include <SDL.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "imgui.h"

namespace netplay_screens {

static const ImVec4 kGood{0.45f, 0.9f, 0.5f, 1.0f}, kBad{1.0f, 0.55f, 0.4f, 1.0f}, kNote{1.0f, 0.85f, 0.3f, 1.0f};

// "Copied." beside a button for a few seconds.
static void copy_button(const char* label, const std::string& text, uint32_t& at) {
    if (ImGui::Button(label)) at = SDL_SetClipboardText(text.c_str()) == 0 ? SDL_GetTicks() | 1 : 0;
    if (at && SDL_GetTicks() - at < 3000) {
        ImGui::SameLine();
        ImGui::TextDisabled("Copied.");
    }
}

static void wrapped(const ImVec4& c, const std::string& s) {
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::TextWrapped("%s", s.c_str());
    ImGui::PopStyleColor();
}

// GCN_NETPLAY_PRESS: whether the test presses this button.
static bool pressed(const char* name) {
    static const std::string want = getenv("GCN_NETPLAY_PRESS") ? getenv("GCN_NETPLAY_PRESS") : "";
    static bool done = false;
    if (done || want != name) return false;
    // Once: not in the program that this one starts.
#ifdef _WIN32
    _putenv_s("GCN_NETPLAY_PRESS", "");
#else
    unsetenv("GCN_NETPLAY_PRESS");
#endif
    return done = true;
}

// ---- the page ----

static std::string g_pending;  // what the question on screen asks to start
static void start_pending() {
    netplay::set_request(g_pending);
    overlay::reset_console();
}

static char g_code[64];

static void draw_page() {
    if (netplay::active()) {
        const netplay::Status st = netplay::status();
        ImGui::TextWrapped("You play online as player %d.", st.host ? 1 : 2);
        ImGui::Text("Ping %.0f ms, input delay %.0f ms", st.ping_ms, st.delay * 1000.0 / 120);
        if (ImGui::Button("Leave the match"))
            menu::ask("Leave the match? It ends for both players.", [] { restart(Choice::Alone); });
        return;
    }
    ImGui::TextWrapped("Versus with one friend over the internet. One of you hosts and sends the other a code. "
                       "Both need exactly the same version of this program and the same disc.");
    ImGui::Spacing();
    ImGui::TextWrapped("The game starts again to go online. Save first: what you did since your last save is lost.");
    ImGui::Spacing();
#ifdef _WIN32
    ImGui::TextWrapped("The first time, Windows asks if this program may use the network. Allow it for the kind of network "
                       "you are on (at home, mostly Private). Without it, your friend's packets do not arrive.");
    ImGui::Spacing();
#endif
    if (pressed("host")) {
        g_pending = "host";
        start_pending();
    }
    if (pressed("join")) {
        const char* code = getenv("GCN_NETPLAY_CODE");
        g_pending = std::string("join:") + (code ? code : "");
        start_pending();
    }
    if (ImGui::Button("Host a match")) {
        g_pending = "host";
        menu::ask("Start the game again and host a match?", start_pending);
    }
    ImGui::TextWrapped("The next screen checks your connection, then gives you the code for your friend.");
    ImGui::Spacing();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
    const bool enter = ImGui::InputTextWithHint("##code", "Your friend's code", g_code, sizeof g_code,
                                                ImGuiInputTextFlags_CharsNoBlank | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("Paste")) {
        // The code alone, or the whole invite with the code in it.
        if (char* clip = SDL_GetClipboardText()) {
            snprintf(g_code, sizeof g_code, "%s", netplay::find_code(clip).c_str());
            SDL_free(clip);
        }
    }
    std::string why;
    const bool good = g_code[0] && netplay::check_code(g_code, why);
    ImGui::SameLine();
    ImGui::BeginDisabled(!good);
    if (ImGui::Button("Join") || (enter && good)) {
        g_pending = std::string("join:") + g_code;
        menu::ask("Start the game again and join your friend's match?", start_pending);
    }
    ImGui::EndDisabled();
    if (g_code[0] && !good) wrapped(kNote, why);
}

static bool offered() { return netplay::offered() && !input_replay_active(); }
static const bool g_page = (overlay::add_draw("Online/Play with a friend", draw_page, offered), true);

// ---- the screens ----

static void begin(const char* title) {
    const ImGuiIO& io = ImGui::GetIO();
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(io.DisplaySize.x * 0.94f, em * 54), std::min(io.DisplaySize.y * 0.92f, em * 36)),
                             ImGuiCond_Always);
    ImGui::Begin(title, nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                     ImGuiWindowFlags_NoSavedSettings);
}

// Starts the program again with `request` (netplay::set_request).
[[noreturn]] static void start_again(std::string request) {
    netplay::set_request(request);
    netplay::shutdown();
    overlay::reset_console();
    plat_exit_now(1);  // it did not start again
}

// The three ways out after an error or an ended match.
static Choice ways_out(bool again) {
    Choice c = Choice::None;
    ImGui::Spacing();
    if (again) {
        if (ImGui::Button("Try again") || pressed("again")) c = Choice::Again;
        ImGui::SameLine();
    }
    if (ImGui::Button("Play offline") || pressed("alone")) c = Choice::Alone;
    ImGui::SameLine();
    if (ImGui::Button("Quit") || pressed("quit")) c = Choice::Quit;
    return c;
}

// What the host's connection check found (netplay::Reach), and what to do about it.
static void draw_check(const netplay::Status& st) {
    const netplay::Reach& r = st.reach;
    const std::string port = std::to_string(st.port), pc = r.lan_ip.empty() ? "this PC" : "this PC (" + r.lan_ip + ")";
    ImGui::SeparatorText("Your connection");
    if (!r.done) {
        ImGui::TextUnformatted("Asking your router to let your friend's packets in...");
        return;
    }
    if (r.direct) wrapped(kGood, "OK: this PC is on the internet without a router, so no port needs to be opened.");
    else if (r.mapped) wrapped(kGood, "OK: your router (" + r.method + ") sends UDP port " + port + " to this PC.");
    else
        wrapped(kBad, "Your router did not open the port. Your friend can probably not reach you. Do one of these: turn on "
                      "UPnP in your router's settings and try again; forward UDP port " + port + " to " + pc +
                      " in your router's settings; or let your friend host. If you forwarded the port already, go on.");
    if (r.behind_nat)
        wrapped(kBad, "Your router has no public address of its own: another router, or your provider, stands between it "
                      "and the internet. Your friend cannot reach you. Let your friend host, or ask your provider for a "
                      "public IPv4 address.");
    else if (r.public_ok) wrapped(kGood, "OK: your internet address is a public one.");
    else {
        wrapped(kBad, "Your internet address is not known, so there is no code yet. Your router's status page shows it "
                      "(\"WAN\" or \"Internet\" address). Type it here:");
        static char ip[32];
        static std::string why;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        const bool enter = ImGui::InputTextWithHint("##ip", "a.b.c.d", ip, sizeof ip, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button("Make the code") || enter) netplay::set_public_address(ip, why);
        if (!why.empty()) wrapped(kNote, why);
    }
    ImGui::TextWrapped("This check asks only your router. It cannot prove that packets from the internet arrive: a "
                       "firewall on this PC or your provider can still stop them. Only your friend's try shows that it works.");
#ifdef _WIN32
    ImGui::TextWrapped("If Windows asks about the firewall, allow the program for the kind of network you are on. Windows "
                       "Settings > Network & internet says which it is: Private or Public.");
#endif
}

Choice draw_connect() {
    const netplay::Status st = netplay::status();
    begin(st.host ? "Host a match###online" : "Join a match###online");
    Choice c = Choice::None;
    static uint32_t copied_invite, copied_code, copied_lan;
    using Step = netplay::Step;
    if (st.step == Step::Failed) {
        wrapped(kBad, st.error);
        ImGui::TextUnformatted("");
        c = ways_out(true);
        ImGui::End();
        return c;
    }
    if (st.host) {
        draw_check(st);
        if (!st.code.empty()) {
            ImGui::SeparatorText("The code for your friend");
            ImGui::SetWindowFontScale(1.6f);
            ImGui::TextUnformatted(st.code.c_str());
            ImGui::SetWindowFontScale(1.0f);
            copy_button("Copy invite", netplay::invite_text(st.code), copied_invite);
            ImGui::SameLine();
            copy_button("Copy the code only", st.code, copied_code);
            wrapped(kNote, "The code contains your internet address. Send it only to your friend, in a private message. "
                           "Do not post it in public and do not show it in a stream. The next match has another code.");
        }
        if (!st.lan_code.empty()) {
            ImGui::TextDisabled("On your own network (same router), your friend takes this code: %s", st.lan_code.c_str());
            ImGui::SameLine();
            ImGui::PushID("lan");
            copy_button("Copy", st.lan_code, copied_lan);
            ImGui::PopID();
        }
    }
    ImGui::SeparatorText("Progress");
    std::string now;
    char b[160];
    switch (st.step) {
    case Step::Idle:
    case Step::Preparing: now = "Reading the disc image (only the first time takes long)"; break;
    case Step::Router: now = "Checking your connection"; break;
    case Step::Waiting: now = "Waiting for your friend to join"; break;
    case Step::Joining: now = "Looking for your friend's game"; break;
    case Step::Card:
        snprintf(b, sizeof b, "%s: %d%%", st.host ? "Your friend is here. Sending the match" : "Found it. Getting the match", (int)(st.card * 100));
        now = b;
        break;
    case Step::Measuring: now = "Measuring the ping"; break;
    default:
        snprintf(b, sizeof b, "Ping %.0f ms, input delay %.0f ms. Starting the game", st.ping_ms, st.delay * 1000.0 / 120);
        now = b;
        break;
    }
    // Dots that move, so the window shows that it is alive.
    now += std::string(1 + SDL_GetTicks() / 500 % 3, '.');
    ImGui::TextUnformatted(now.c_str());
    if (!st.note.empty()) wrapped(kNote, st.note);
    ImGui::Spacing();
    if (ImGui::Button("Cancel") || pressed("cancel")) c = Choice::Alone;
    ImGui::End();
    return c;
}

Choice draw_end() {
    const netplay::End e = netplay::ended();
    begin("Online match###online");
    wrapped(e.bad ? kBad : kGood, e.text);
    if (!e.advice.empty()) ImGui::TextWrapped("%s", e.advice.c_str());
    // The next match, with a new code.
    const std::string last = netplay::request();
    if (ImGui::Button("Host the next match") || pressed("again")) start_again(last.rfind("host", 0) == 0 ? last : "host");
    const Choice c = ways_out(false);
    ImGui::End();
    return c;
}

void restart(Choice c) {
    start_again(c == Choice::Alone ? "alone" : netplay::request());
}

}  // namespace netplay_screens
