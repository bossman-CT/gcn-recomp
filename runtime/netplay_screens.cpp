// Netplay from the menu: netplay_screens.h.
#include "netplay_screens.h"

#include "input_log.h"
#include "menu.h"
#include "netplay.h"
#include "overlay.h"
#include "platform.h"
#include "report.h"
#include "gx/gl.h"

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

// The game's own word on online play (netplay::set_notice), first on the page and on each screen, and
// the version, which two players compare when a join is refused.
static void draw_notice() {
    if (netplay::notice()) {
        wrapped(kNote, netplay::notice());
        ImGui::Spacing();
    }
    if (!netplay::notice() || !strstr(netplay::notice(), netplay::version_label()))
        ImGui::TextDisabled("Your version: %s", netplay::version_label());
}

// GCN_NETPLAY_PRESS: whether the test presses this button.
static bool pressed(const char* name) {
    static const std::string want = getenv("GCN_NETPLAY_PRESS") ? getenv("GCN_NETPLAY_PRESS") : "";
    static bool done = false;
    if (done || want != name) return false;
    // Once: not in the program that this one starts. Nor does the menu open there (GCN_MENU_OPEN),
    // which would pause the match.
    for (const char* v : {"GCN_NETPLAY_PRESS", "GCN_MENU_OPEN"})
#ifdef _WIN32
        _putenv_s(v, "");
#else
        unsetenv(v);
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
// What is wrong with the version in the pasted invite, and the code that came with it.
static std::string g_invite_warning, g_invite_code;
static bool other_version() { return !g_invite_warning.empty() && g_invite_code == g_code; }
static void take_text(const char* text) {
    snprintf(g_code, sizeof g_code, "%s", netplay::find_code(text).c_str());
    g_invite_warning = netplay::invite_warning(text);
    g_invite_code = g_code;
}

static const char kJoinerAddress[] = "You connect directly to your friend's PC, so your friend can see your internet address. "
                                     "Join only a person you trust.";

// The field for a friend's code. True when the player asks to join with a good one.
static bool code_field() {
    bool pasted = false;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
    const bool enter = ImGui::InputTextWithHint("##code", "Your friend's code", g_code, sizeof g_code,
                                                ImGuiInputTextFlags_CharsNoBlank | ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("Paste")) {
        // The code alone, or the whole invite with the code in it.
        if (char* clip = SDL_GetClipboardText()) {
            take_text(clip);
            pasted = true;
            SDL_free(clip);
        }
    }
    // GCN_NETPLAY_PASTE=<text>, "\\n" for a new line: a test pastes it, with no clipboard.
    static const char* paste = getenv("GCN_NETPLAY_PASTE");
    if (paste) {
        std::string text = paste;
        for (size_t at; (at = text.find("\\n")) != std::string::npos;) text.replace(at, 2, "\n");
        take_text(text.c_str());
        pasted = true;
        paste = nullptr;
    }
    std::string why;
    const bool good = g_code[0] && netplay::check_code(g_code, why);
    ImGui::SameLine();
    ImGui::BeginDisabled(!good);
    const bool join = ImGui::Button("Join") || (enter && good);
    ImGui::EndDisabled();
    if (g_code[0] && !good) wrapped(kNote, why);
    if (other_version()) wrapped(kBad, g_invite_warning);
    ImGui::TextWrapped("%s", kJoinerAddress);
    if (pasted) ImGui::SetScrollHereY(1.0f);  // what is said about it can be below the window's edge
    return join || (good && pressed("ask-join"));
}

static void draw_page() {
    if (netplay::active()) {
        const netplay::Status st = netplay::status();
        ImGui::TextWrapped("You play online as player %d.", st.host ? 1 : 2);
        ImGui::Text("Ping %.0f ms, input delay %.0f ms", st.ping_ms, st.delay * 1000.0 / 120);
        if (const char* note = netplay::page_note(true)) ImGui::TextWrapped("%s", note);
        ImGui::TextWrapped("Settings that change the game are the host's in this match. The menu shows them with \"(the host's)\".");
        ImGui::Spacing();
        if (ImGui::Button("Leave the match"))
            menu::ask("Leave the match? It ends for both players.", [] { restart(Choice::Alone); });
        ImGui::TextDisabled("Your version: %s", netplay::version_label());
        return;
    }
    draw_notice();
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
    if (code_field()) {
        g_pending = std::string("join:") + g_code;
        static std::string question;
        question = std::string(other_version() ? g_invite_warning + "\n\n" : "") + kJoinerAddress +
                   (other_version() ? "\n\nStart the game again and try to join all the same?" : "\n\nStart the game again and join your friend's match?");
        menu::ask(question.c_str(), start_pending);
    }
    if (const char* note = netplay::page_note(false)) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", note);
    }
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

// The numbers of the match, and a report to send with them (report.h).
static void draw_record() {
    static const std::string record = netplay::last_session();
    static uint32_t copied;
    if (record.find("Ping: ") != std::string::npos) {  // it was played; else the error above says it all
        ImGui::SeparatorText("This match");
        ImGui::TextWrapped("%s", record.c_str());
    }
    ImGui::Spacing();
    copy_button("Copy a report", report::build((const char*)glGetString(GL_RENDERER), (const char*)glGetString(GL_VERSION)).text, copied);
    ImGui::TextWrapped("The report has your system, your settings and the numbers of the match. It has no address, no code and "
                       "no game data. Help > Report a problem shows it too, after you play offline.");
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
                      "UPnP in your router's settings and select Check again; forward UDP port " + port + " to " + pc +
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
                       "Settings > Network & internet says which it is: Private or Public. If you gave another answer before, "
                       "Windows may not ask again. Then open %s, and allow this game there.", netplay::firewall_page());
#endif
}

// Something about the connection was not good, and the player may mend it while the host waits.
static bool can_check_again(const netplay::Status& st) {
    return st.reach.done && ((!st.reach.mapped && !st.reach.direct) || !st.reach.public_ok);
}

// A code with its secret and its address hidden: the prefix stays.
static std::string hidden(std::string code) {
    for (size_t i = code.find('-') + 1; i < code.size(); i++)
        if (code[i] != '-') code[i] = '*';
    return code;
}

Choice draw_connect() {
    const netplay::Status st = netplay::status();
    begin(st.host ? "Host a match###online" : "Join a match###online");
    draw_notice();
    Choice c = Choice::None;
    static uint32_t copied_invite, copied_code, copied_lan;
    using Step = netplay::Step;
    if (st.step == Step::Failed) {
        wrapped(kBad, st.error);
        if (!st.host) {
            static bool first = true;
            if (first && netplay::request().rfind("join:", 0) == 0) snprintf(g_code, sizeof g_code, "%s", netplay::request().c_str() + 5);
            first = false;
            if (code_field()) start_again(std::string("join:") + g_code);
        }
        draw_record();
        c = ways_out(st.host || netplay::request().empty());
        ImGui::End();
        return c;
    }
    if (st.host) {
        if (can_check_again(st) || st.reach.behind_nat) wrapped(kBad, "Your friend can probably not reach you. See Your connection below.");
        if (!st.turned_away.empty()) wrapped(kBad, st.turned_away);
        // Hidden until the host asks: a stream or a shared screen would show the address to everybody.
        static bool show;
        if (!st.code.empty()) {
            ImGui::SeparatorText("The invite for your friend");
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.5f, 0.25f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 0.62f, 0.31f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.24f, 0.72f, 0.36f, 1.0f));
            ImGui::SetWindowFontScale(1.6f);
            copy_button("Copy invite", netplay::invite_text(st.code), copied_invite);
            ImGui::SetWindowFontScale(1.0f);
            ImGui::PopStyleColor(3);
            ImGui::TextUnformatted((show ? st.code : hidden(st.code)).c_str());
            ImGui::SameLine();
            if (ImGui::Button(show ? "Hide the code###show" : "Show the code###show") || pressed("show")) show = !show;
            ImGui::SameLine();
            copy_button("Copy the code only", st.code, copied_code);
            wrapped(kNote, "The invite and the code contain your internet address. Send them only to your friend, in a private "
                           "message. Do not post them in public, and do not show the code in a stream. The next session has "
                           "another code.");
        }
        if (!st.lan_code.empty()) {
            ImGui::TextDisabled("On your own network (same router), your friend takes this code:");
            ImGui::TextUnformatted((show ? st.lan_code : hidden(st.lan_code)).c_str());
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
    case Step::Measuring: now = st.host ? "Your friend is here. Measuring the ping" : "Found it. Measuring the ping"; break;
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
    if (st.host && st.step == Step::Waiting && can_check_again(st)) {
        ImGui::SameLine();
        if (ImGui::Button("Check again") || pressed("check")) c = Choice::Again;  // the same request from the start
    }
    if (st.host) draw_check(st);
    ImGui::End();
    return c;
}

Choice draw_end() {
    const netplay::End e = netplay::ended();
    begin("Online match###online");
    draw_notice();
    wrapped(e.bad ? kBad : kGood, e.text);
    if (!e.advice.empty()) ImGui::TextWrapped("%s", e.advice.c_str());
    draw_record();
    // The next match, with the same roles or the other way round. Each has a code of its own.
    ImGui::SeparatorText("Play again");
    const std::string last = netplay::request();
    if (ImGui::Button("Host the next match") || pressed("again")) start_again(last.rfind("host", 0) == 0 ? last : "host");
    ImGui::TextWrapped("Or your friend hosts and sends you the new code:");
    if (code_field()) start_again(std::string("join:") + g_code);
    const Choice c = ways_out(false);
    ImGui::End();
    return c;
}

void restart(Choice c) {
    start_again(c == Choice::Alone ? "alone" : netplay::request());
}

}  // namespace netplay_screens
