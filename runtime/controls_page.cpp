// The menu's Controls > Players and Controls > Remap pages: which controller is which
// player (input_ports::swap), and each player's controls, bound by pressing the control to
// use and saved in controls.txt's menu block (input_map_menu_set). Desktop only.
#include "overlay.h"
#include "menu.h"
#include "input_map.h"
#include "input_ports.h"
#include <SDL.h>
#include "imgui.h"
#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

namespace overlay {
namespace {

struct Row { const char* target; const char* label; };
const Row kRows[] = {
    {"A", "A"}, {"B", "B"}, {"X", "X"}, {"Y", "Y"}, {"Z", "Z"}, {"L", "L"}, {"R", "R"}, {"start", "Start"},
    {"dpad_up", "D-pad up"}, {"dpad_down", "D-pad down"}, {"dpad_left", "D-pad left"}, {"dpad_right", "D-pad right"},
    {"stick_up", "Stick up"}, {"stick_down", "Stick down"}, {"stick_left", "Stick left"}, {"stick_right", "Stick right"},
    {"cstick_up", "C-stick up"}, {"cstick_down", "C-stick down"}, {"cstick_left", "C-stick left"},
    {"cstick_right", "C-stick right"},
};
const int kRowCount = (int)(sizeof kRows / sizeof kRows[0]);
const uint32_t kTimeoutMs = 8000;

int g_player;           // the port the Remap page shows
std::string g_message;  // the last change's problem, if any

// ---- waiting for a press ----
enum class Cap { Idle, Listening, Releasing };
Cap g_cap = Cap::Idle;
int g_cap_port, g_cap_row;
bool g_cap_keys;  // the keyboard's family: a key or a mouse button; else the port's controller
uint32_t g_cap_since;
bool g_armed[SDL_CONTROLLER_AXIS_MAX];  // the axis has been near rest since the wait began

void apply(int port, int row, bool keys, const std::string& source);

SDL_GameController* pad_of(int port) {
    const int id = input_ports::controller_id(port);
    return id < 0 ? nullptr : SDL_GameControllerFromInstanceID((SDL_JoystickID)id);
}

// Whether the port's controller is let go: no button down, every axis near rest.
bool pad_at_rest(int port) {
    SDL_GameController* c = pad_of(port);
    if (!c) return true;
    for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; b++)
        if (SDL_GameControllerGetButton(c, (SDL_GameControllerButton)b)) return false;
    for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; a++)
        if (abs(SDL_GameControllerGetAxis(c, (SDL_GameControllerAxis)a)) > 8000) return false;
    return true;
}

bool on_event(const SDL_Event& e);

// The menu moves with the controller again once the press that answered is let go, so that
// the same press doesn't also choose something in the menu.
void release_or_wait() {
    if (pad_at_rest(g_cap_port)) {
        g_cap = Cap::Idle;
        set_capture(nullptr);
        set_gamepad_nav(true);
    } else {
        g_cap = Cap::Releasing;
    }
}

void finish(const std::string& source) {
    const int port = g_cap_port, row = g_cap_row;
    const bool keys = g_cap_keys;
    release_or_wait();
    apply(port, row, keys, source);
}

void cancel() { release_or_wait(); }

void begin(int port, int row, bool keys) {
    g_cap = Cap::Listening;
    g_cap_port = port;
    g_cap_row = row;
    g_cap_keys = keys;
    g_cap_since = SDL_GetTicks();
    g_message.clear();
    SDL_GameController* c = pad_of(port);
    for (int a = 0; a < SDL_CONTROLLER_AXIS_MAX; a++)
        g_armed[a] = !c || abs(SDL_GameControllerGetAxis(c, (SDL_GameControllerAxis)a)) < 8000;
    set_gamepad_nav(false);
    set_capture(on_event);
}

std::string quoted(const std::string& s) { return s.find(' ') != std::string::npos ? "\"" + s + "\"" : s; }

bool on_event(const SDL_Event& e) {
    if (g_cap == Cap::Releasing) {
        if (pad_at_rest(g_cap_port)) {
            g_cap = Cap::Idle;
            set_capture(nullptr);
            set_gamepad_nav(true);
        }
        return false;
    }
    if (g_cap != Cap::Listening) return false;
    const int id = input_ports::controller_id(g_cap_port);
    switch (e.type) {
    case SDL_KEYDOWN: {
        if (e.key.repeat) return true;
        const SDL_Scancode k = e.key.keysym.scancode;
        if (k == SDL_SCANCODE_ESCAPE) cancel();
        else if (g_cap_keys && k != SDL_SCANCODE_F1 && k != SDL_SCANCODE_F11) finish("key " + quoted(SDL_GetScancodeName(k)));
        return true;
    }
    case SDL_KEYUP: case SDL_TEXTINPUT: case SDL_TEXTEDITING: case SDL_MOUSEBUTTONUP: case SDL_MOUSEWHEEL:
    case SDL_CONTROLLERBUTTONUP:
        return true;
    case SDL_MOUSEBUTTONDOWN: {
        if (!g_cap_keys) { cancel(); return true; }
        static const char* const kNames[] = {"", "left", "middle", "right", "x1", "x2"};
        if (e.button.button >= 1 && e.button.button <= 5) finish(std::string("mouse ") + kNames[e.button.button]);
        return true;
    }
    case SDL_CONTROLLERBUTTONDOWN: {
        const int b = e.cbutton.button;
        if (b == SDL_CONTROLLER_BUTTON_BACK || b == SDL_CONTROLLER_BUTTON_GUIDE) cancel();
        else if (!g_cap_keys && (int)e.cbutton.which == id)
            finish(std::string("gamepad ") + SDL_GameControllerGetStringForButton((SDL_GameControllerButton)b));
        return true;
    }
    case SDL_CONTROLLERAXISMOTION: {
        if (g_cap_keys || (int)e.caxis.which != id || e.caxis.axis >= SDL_CONTROLLER_AXIS_MAX) return true;
        const int a = e.caxis.axis, v = e.caxis.value;
        if (abs(v) < 8000) g_armed[a] = true;
        else if (g_armed[a] && abs(v) > 24000) {
            std::string n = SDL_GameControllerGetStringForAxis((SDL_GameControllerAxis)a);
            if (a != SDL_CONTROLLER_AXIS_TRIGGERLEFT && a != SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
                // Up and right are positive in controls.txt; SDL has up negative.
                const bool y = a == SDL_CONTROLLER_AXIS_LEFTY || a == SDL_CONTROLLER_AXIS_RIGHTY;
                n += (y ? v < 0 : v > 0) ? "+" : "-";
            }
            finish("gamepad " + n);
        }
        return true;
    }
    default:
        return false;
    }
}

// ---- changing a binding ----
bool contains(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
std::string first_word(const std::string& s) { return s.substr(0, s.find(' ')); }

void set(int port, const char* target, const std::string& source, bool keys) {
    std::string err;
    if (!input_map_menu_set(port, target, source, keys, &err) && g_message.empty()) g_message = err;
}

// Binds `source` to the row's pad control, as a player expects a remap to behave: a control
// that had the source gets the row's old one (the two swap), and a control left with
// nothing by the change (the other half of a stick, whose default goes with the whole
// axis) keeps what it had.
void apply(int port, int row, bool keys, const std::string& source) {
    std::vector<std::vector<std::string>> before(kRowCount);
    for (int i = 0; i < kRowCount; i++) before[i] = input_ports::sources(port, kRows[i].target, keys);
    std::string old;
    for (const std::string& s : before[row])
        if (first_word(s) == first_word(source)) { old = s; break; }
    if (old.empty() && !before[row].empty()) old = before[row][0];
    if (old == source) return;
    set(port, kRows[row].target, source, keys);
    for (int i = 0; i < kRowCount; i++)
        if (i != row && contains(before[i], source)) set(port, kRows[i].target, old.empty() ? (keys ? "key none" : "none") : old, keys);
    for (int i = 0; i < kRowCount; i++)
        if (i != row && !before[i].empty() && !contains(before[i], source) &&
            input_ports::sources(port, kRows[i].target, keys).empty())
            set(port, kRows[i].target, before[i][0], keys);
}

// ---- drawing ----
// A PlayStation face button's shape, in its colour, a line high; nothing for other labels.
void glyph(const std::string& label) {
    const int kind = label == "Cross" ? 0 : label == "Circle" ? 1 : label == "Square" ? 2 : label == "Triangle" ? 3 : -1;
    if (kind < 0) return;
    const float h = ImGui::GetTextLineHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* d = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + h * 0.5f, p.y + h * 0.5f);
    const float r = h * 0.34f, t = std::max(1.0f, h * 0.11f);
    switch (kind) {
    case 0: {
        const ImU32 col = IM_COL32(124, 178, 232, 255);
        d->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, t);
        d->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), col, t);
        break;
    }
    case 1: d->AddCircle(c, r, IM_COL32(255, 102, 102, 255), 0, t); break;
    case 2: d->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), IM_COL32(240, 143, 208, 255), 0.0f, 0, t); break;
    default:
        d->AddTriangle(ImVec2(c.x, c.y - r), ImVec2(c.x - r * 1.15f, c.y + r * 0.85f), ImVec2(c.x + r * 1.15f, c.y + r * 0.85f),
                       IM_COL32(64, 224, 176, 255), t);
        break;
    }
    ImGui::Dummy(ImVec2(h, h));
    ImGui::SameLine(0.0f, h * 0.2f);
}

void draw_sources(int port, const std::vector<std::string>& sources) {
    if (sources.empty()) {
        ImGui::TextDisabled("Nothing");
        return;
    }
    for (size_t i = 0; i < sources.size(); i++) {
        if (i) {
            ImGui::SameLine();
            ImGui::TextDisabled("or");
            ImGui::SameLine();
        }
        const std::string l = input_ports::source_label(port, sources[i]);
        glyph(l);
        ImGui::TextUnformatted(l.c_str());
    }
}

std::string player_name(int port) {
    const std::string d = input_ports::describe(port);
    return "Player " + std::to_string(port + 1) + ": " + (d.empty() ? "nothing connected" : d);
}

void draw_players() {
    ImGui::TextWrapped("A controller takes the first free player when it connects. The keyboard is always player 1. "
                       "Move to swaps two players' controllers for this session.");
    ImGui::Spacing();
    for (int p = 0; p < 4; p++) {
        ImGui::PushID(p);
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Player %d", p + 1);
        ImGui::SameLine(ImGui::GetFontSize() * 5.0f);
        const std::string d = input_ports::describe(p);
        if (d.empty()) ImGui::TextDisabled("Not connected");
        else ImGui::TextUnformatted(d.c_str());
        if (input_ports::controller_id(p) >= 0) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Identify")) input_ports::identify(p);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
            if (ImGui::BeginCombo("##move", "Move to", ImGuiComboFlags_HeightSmall)) {
                for (int q = 0; q < 4; q++) {
                    if (q == p) continue;
                    const std::string name = "Player " + std::to_string(q + 1);
                    if (ImGui::Selectable(name.c_str())) input_ports::swap(p, q);
                }
                ImGui::EndCombo();
            }
        }
        ImGui::PopID();
    }
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Identify shakes that controller. To keep a controller on one player, name it in controls.txt "
                       "(device = ...).");
    ImGui::PopStyleColor();
}

// One cell: what drives the control, which starts a wait for a new press when chosen, and a
// "..." button for Change, Clear and Default.
void draw_cell(int port, int row, bool keys, bool can) {
    ImGui::PushID(keys ? 1000 + row : row);
    if (g_cap == Cap::Listening && g_cap_port == port && g_cap_row == row && g_cap_keys == keys) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), keys ? "Press a key or a mouse button (Esc cancels)"
                                                                 : "Press a button or move a stick (Back cancels)");
        ImGui::PopID();
        return;
    }
    const ImGuiStyle& st = ImGui::GetStyle();
    const float more_w = ImGui::CalcTextSize("...").x + st.FramePadding.x * 2.0f;
    const float w = std::max(ImGui::GetContentRegionAvail().x - more_w - st.ItemSpacing.x, 1.0f);
    const float h = ImGui::GetFrameHeight();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const bool idle = g_cap == Cap::Idle;
    ImGui::BeginDisabled(!idle || !can);
    ImGui::SetNextItemAllowOverlap();
    if (ImGui::Selectable("##bind", false, ImGuiSelectableFlags_None, ImVec2(w, h))) begin(port, row, keys);
    ImGui::EndDisabled();
    ImGui::SameLine();
    const ImVec2 more = ImGui::GetCursorScreenPos();
    ImGui::PushClipRect(start, ImVec2(start.x + w, start.y + h), true);
    ImGui::SetCursorScreenPos(ImVec2(start.x + st.FramePadding.x, start.y + st.FramePadding.y));
    draw_sources(port, input_ports::sources(port, kRows[row].target, keys));
    ImGui::PopClipRect();
    ImGui::SetCursorScreenPos(more);
    ImGui::BeginDisabled(!idle);
    if (ImGui::Button("...")) ImGui::OpenPopup("##cell");
    ImGui::EndDisabled();
    if (ImGui::BeginPopup("##cell")) {
        ImGui::BeginDisabled(!can);
        if (ImGui::Selectable("Change")) begin(port, row, keys);
        ImGui::EndDisabled();
        if (ImGui::Selectable("Clear: nothing drives it")) {
            g_message.clear();
            set(port, kRows[row].target, keys ? "key none" : "none", keys);
        }
        if (!input_map_menu_get(port, kRows[row].target, keys).empty() && ImGui::Selectable("Default: what it had")) {
            g_message.clear();
            set(port, kRows[row].target, "", keys);
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
}

void draw_remap() {
    if (g_cap == Cap::Listening && SDL_GetTicks() - g_cap_since > kTimeoutMs) cancel();
    if (g_cap == Cap::Releasing && pad_at_rest(g_cap_port)) {
        g_cap = Cap::Idle;
        set_capture(nullptr);
        set_gamepad_nav(true);
    }
    ImGui::BeginDisabled(g_cap != Cap::Idle);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 24.0f);
    if (ImGui::BeginCombo("Player", player_name(g_player).c_str())) {
        for (int p = 0; p < 4; p++)
            if (ImGui::Selectable(player_name(p).c_str(), p == g_player)) g_player = p;
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    const int port = g_player;
    const bool pad = input_ports::controller_id(port) >= 0;
    if (!pad) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("No controller is on this player now: connect one to change its controller column.");
        ImGui::PopStyleColor();
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##remap", 3, flags)) {
        ImGui::TableSetupColumn("GameCube", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 7.0f);
        ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Keyboard and mouse", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int r = 0; r < kRowCount; r++) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(kRows[r].label);
            ImGui::TableSetColumnIndex(1);
            draw_cell(port, r, false, pad);
            ImGui::TableSetColumnIndex(2);
            draw_cell(port, r, true, true);
        }
        ImGui::EndTable();
    }
    if (!g_message.empty()) ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", g_message.c_str());
    ImGui::BeginDisabled(g_cap != Cap::Idle);
    const std::string reset = "Reset player " + std::to_string(port + 1) + " to the defaults";
    if (ImGui::Button(reset.c_str())) {
        g_message.clear();
        input_map_menu_reset(port);
    }
    ImGui::EndDisabled();
    ImGui::TextWrapped("Choose a control, then press what to use. When you give a control another one's button, "
                       "the two swap. \"...\" has Clear (nothing drives it) and Default (back to what it had). Your "
                       "choices are saved at the end of controls.txt; the rest of the file stays as it is.");
}

const bool s_pages = [] {
    menu::layout("Controls", {"Players", "Remap", "Controller"});
    add_draw("Controls/Players", draw_players);
    add_draw("Controls/Remap", draw_remap);
    return true;
}();

}  // namespace
}  // namespace overlay
