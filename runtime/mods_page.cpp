// The menu's Mods page: every mod in the mods folder, on or off, and their order. The work is
// mods.h's. A change applies at the next start, which the page offers (overlay::reset_console).
#include "menu.h"
#include "mods.h"
#include "gx/texture_pack.h"
#include "netplay.h"
#include "input_log.h"
#include "overlay.h"
#include "imgui.h"
#include <algorithm>
#include <string>
#include <vector>

namespace overlay {
namespace {

const mods::Mod* find(const std::string& folder) {
    for (const mods::Mod& m : mods::all())
        if (mods::lower(m.folder) == mods::lower(folder)) return &m;
    return nullptr;
}

void bad_text(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.55f, 0.45f, 1.0f));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

void draw_textures(const texpack::ModTextures& t) {
    if (!t.read) {
        ImGui::TextDisabled("Its textures are being read.");
        return;
    }
    ImGui::TextDisabled("Textures: %d", t.files);  // each is read, and can fail, when it is first drawn
    if (t.lost) ImGui::TextWrapped("A later mod has %d of its textures too, and wins.", t.lost);
    if (t.refused == 1) ImGui::TextWrapped("Not used: %s", t.why.c_str());
    else if (t.refused) ImGui::TextWrapped("%d textures are not used. The first: %s", t.refused, t.why.c_str());
}

// One mod's row. `at` is its place among the mods that are on, or -1.
void draw_row(const std::string& folder, const mods::Mod* m, int at, std::vector<std::string>& on, bool& changed) {
    ImGui::PushID(folder.c_str());
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    bool check = at >= 0;
    // One that cannot be used can be turned off, but not on.
    ImGui::BeginDisabled(at < 0 && (!m || !m->problem.empty()));
    if (ImGui::Checkbox("##on", &check)) {
        if (check) on.push_back(folder);
        else on.erase(on.begin() + at);
        changed = true;
    }
    ImGui::EndDisabled();
    ImGui::TableNextColumn();
    if (!m) {
        ImGui::TextWrapped("%s", folder.c_str());
        bad_text("The mods folder does not have it.");
    } else {
        const std::string title = m->about.name + (m->about.version.empty() ? "" : "  " + m->about.version);
        ImGui::TextWrapped("%s", title.c_str());
        if (!m->about.author.empty()) ImGui::TextDisabled("by %s", m->about.author.c_str());
        if (!m->about.text.empty()) ImGui::TextWrapped("%s", m->about.text.c_str());
        if (!m->problem.empty()) bad_text("It cannot be used: " + m->problem + ".");
        if (m->running && (m->used || m->textures < 0))
            ImGui::TextDisabled("In use now: %d %s", m->used, m->used == 1 ? "file" : "files");
        if (m->textures >= 0) draw_textures(texpack::mod_textures((size_t)m->textures));
        for (const std::string& n : m->notes) ImGui::TextWrapped("%s", n.c_str());
        if (!m->warnings.empty()) {
            bad_text("The game can stop with this mod: the loader cannot check if these files fit in its memory.");
            for (const std::string& n : m->warnings) ImGui::TextWrapped("%s", n.c_str());
        }
    }
    ImGui::TableNextColumn();
    if (at >= 0) {
        ImGui::BeginDisabled(at == 0);
        if (ImGui::Button("Up")) {
            std::swap(on[at], on[at - 1]);
            changed = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(at + 1 >= (int)on.size());
        if (ImGui::Button("Down")) {
            std::swap(on[at], on[at + 1]);
            changed = true;
        }
        ImGui::EndDisabled();
    }
    ImGui::PopID();
}

void draw_mods() {
    ImGui::TextWrapped("A mod replaces files of the game's disc, or the pictures that the game draws. To add one, put its folder in the folder named mods "
                       "beside the game, and start the game again. Use mods only from people "
                       "you trust. A mod that is made from the game's files or its text is for your own use only: you must not share it.");
    if (mods::all().empty() && mods::chosen().empty()) {
        ImGui::TextDisabled("There are no mods.");
        return;
    }
    std::vector<std::string> on = mods::chosen();
    const std::vector<std::string> before = on;  // the rows below keep to it while a click changes `on`
    bool changed = false;
    const float em = ImGui::GetFontSize();
    if (ImGui::BeginTable("##mods", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("##on", ImGuiTableColumnFlags_WidthFixed, em * 2.0f);
        ImGui::TableSetupColumn("Mod", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##order", ImGuiTableColumnFlags_WidthFixed, em * 8.0f);
        for (size_t i = 0; i < before.size() && !changed; i++) draw_row(before[i], find(before[i]), (int)i, on, changed);
        for (const mods::Mod& m : mods::all())
            if (!changed && mods::index_of(before, m.folder) < 0) draw_row(m.folder, &m, -1, on, changed);
        ImGui::EndTable();
    }
    if (changed) mods::choose(on);
    ImGui::TextWrapped("The mods that are on come first, in their order. If two replace the same file or picture, "
                       "the lower one wins.");
    if (netplay::active() || input_replay_active()) {
        ImGui::TextWrapped("This run uses the mods of its replay or online session. A change is for your next own run.");
        return;
    }
    // What would run if the game started again now: the mods that are on and can be used.
    std::vector<std::string> next;
    for (const std::string& f : mods::chosen())
        if (const mods::Mod* m = find(f); m && m->problem.empty()) next.push_back(m->folder);
    if (next == mods::running()) return;
    ImGui::TextWrapped("The change applies when the game starts again.");
    if (ImGui::Button("Restart the game"))
        menu::ask("Start the game again with these mods? Progress you have not saved is lost.", reset_console);
}

const bool s_page = [] {
    add_draw("Mods", draw_mods);
    return true;
}();

}  // namespace
}  // namespace overlay
